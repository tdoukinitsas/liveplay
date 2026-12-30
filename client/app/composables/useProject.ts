// =====================================================================
// useProject.ts
// ---------------------------------------------------------------------
// Project state hook. The *server* owns the canonical project document
// (it's responsible for reading/writing .liveplay files and feeding
// audio items into the engine). The client maintains a reactive mirror
// of that document — components mutate it as before, and a debounced
// watcher pushes changes back to the server.
//
// Migration intent (Milestone 1): all file I/O goes through
// `useLiveplayServer`. The Electron `window.electronAPI` file methods
// are no longer used here — the server may be running on a different
// machine and Electron file paths only make sense on the same host.
//
// The public API of this composable is preserved so the existing
// components (PlaylistView, CartSlot, PropertiesPanel, etc.) can keep
// mutating `currentProject.value` and have those changes propagate.
// =====================================================================
import { v4 as uuidv4 } from 'uuid';
import { markRaw, nextTick, toRaw, triggerRef } from 'vue';
import { insertIndexForTab, keepingGotoTargets, tabsOf } from '~/utils/tabs';
import type {
  Project,
  AudioItem,
  GroupItem,
  BaseItem,
  Theme,
  CartItem
} from '~/types/project';
import { DEFAULT_CART_SLOT_KEYS, BUS_SCHEMA_VERSION, anchorStartNextMarker } from '~/types/project';
import { applyAutoProcessing, buildWaveformFromChannels } from '~/utils/audio';
import {
  formatDisplayIndexPath,
  normalizeIndexDisplayStart,
  parseDisplayIndexPath,
} from '~/utils/indexDisplay';

// ---------------------------------------------------------------------------
// MODULE-SCOPED state for cross-call coordination.
//
// `useProject()` is invoked once per component (35+ components do so), so any
// variables declared inside the function body live in a per-call closure.
// That used to mean every component installed its OWN set of debounced
// watchers (theme, settings, cart, items, fallback) — N watchers all firing
// on every reactive change, producing N parallel PATCH/POST/PUT calls. That
// in turn produced N broadcast echoes which fed back into the watchers, and
// the system melted down.
//
// The reactive *state* is already shared (via Nuxt's useState), so we only
// need to install the sync watchers exactly once for the whole app. The
// guard below is that one-shot latch; the install hooks are kept here so
// streamItemPages / closeProject (which live inside the per-call closure)
// can still poke into the single global watcher block.
// ---------------------------------------------------------------------------
// Detached windows (cart player, mixer) hold a one-shot IPC copy of the
// project rather than owning it. They deliberately run without the sync
// watchers — diffing that copy against itself would push phantom edits — and
// for the same reason they must never author a whole-document save: the copy
// can be older than what the server holds, so pushing it back would undo work
// done in the main window. Anything a detached window creates has to reach the
// server through a targeted endpoint instead, which is also what makes the
// main window converge (it applies the resulting doc_patch).
export const isSecondaryWindow = typeof window !== 'undefined'
  ? (() => {
      const q = new URLSearchParams(window.location.search);
      return q.get('cartWindow') === '1' || q.get('mixerWindow') === '1'
        || q.get('playlistWindow') === '1';
    })()
  : false;

let _syncWatchersInstalled = false;
let _refreshItemsBaselineAfterHydrate: () => void = () => {};
let _captureBaselinesFn: () => void = () => {};
// The item stream that is current; see streamItemPages.
let _itemStreamSeq = 0;
// The stream still filling the project (its seq), or 0 when none is: while
// one is open this window holds only part of the show (R2-07).
let _itemStreamOpen = 0;
// Bridges endItemBatch (outer composable scope) to syncItemsDiff (defined
// inside the one-time sync-watcher init block) — see endItemBatch's comment
// for why calling this directly, not just captureBaselines, matters.
let _syncItemsDiffFn: () => Promise<void> = async () => {};
let _installItemsWatcherFn:   null | (() => void) = null;
let _uninstallItemsWatcherFn: null | (() => void) = null;

// ---------------------------------------------------------------------------
// Whole-document save debouncing (decision D13).
//
// saveProject() is called from ~15 different call sites across the app (drag
// batches, cart ops, properties-panel field commits, etc.) — a single user
// edit gesture can trigger it more than once (e.g. a slider firing several
// `change` events, or a handler that both mutates state directly AND calls
// saveProject()). Each call used to hit the server immediately
// (POST /api/project/save with a full document snapshot), so one edit could
// produce a burst of redundant whole-document writes within the same second.
//
// Module-scoped (not per-useProject()-call) so the debounce coalesces across
// every component instance, not just calls from the same closure. A
// non-forced saveProject() call schedules a single trailing 300 ms flush;
// every caller in that window shares the same outbound save and its result.
// `force` (File > Save, autosave toggle, project close, app quit) bypasses
// the wait and flushes synchronously with whatever is already scheduled, so
// no edit is ever lost to a debounce window the app is about to tear down.
// ---------------------------------------------------------------------------
let _saveDebounceTimer: ReturnType<typeof setTimeout> | null = null;
let _saveDebounceWaiters: Array<(ok: boolean) => void> = [];
// Which show the pending save was asked for (see showIdentity): a save
// scheduled for one show never goes out once another is open (R2-07).
let _saveDebounceShow = '';

// UUIDs of items that were just added in this session and are waiting for
// their first waveform so that auto-process (trim + normalise) can run.
// Items loaded from the saved project file are NEVER added here — only
// items created via addItem() with no pre-existing waveform. The set is
// cleared on project close/open so stale entries don't accumulate.
const _autoProcessPendingUuids = new Set<string>();

// ---------------------------------------------------------------------------
// Client-side waveform cache (uuid -> WaveformData).
// ---------------------------------------------------------------------------
// Waveform peaks are CLIENT/worker-owned: they're generated locally and
// deliberately stripped from every sync payload to the server (the server has
// no peaks). That means any time the server re-broadcasts project state for
// multi-client sync — an item_updated echo, a remove+re-add reorder, or a
// full project_changed restream — the item objects come back WITHOUT a
// waveform. Re-rendering from those would blank every waveform on, e.g., an
// "auto-adjust volume" press.
//
// The fix is to treat the client as the source of truth for waveforms: cache
// each waveform by uuid as it arrives, and re-attach it to any item that
// reappears from the server missing one. The peaks never change unless the
// underlying media is re-imported (a new uuid), so a uuid-keyed cache is
// always valid for the session. Cleared on project close.
const _waveformCache = new Map<string, any>();

const cacheWaveform = (uuid: string, wf: any): void => {
  if (uuid && wf && Array.isArray(wf.peaks) && wf.peaks.length > 0) {
    _waveformCache.set(uuid, markRaw(wf));
  }
};

// Ensure an audio item carries its waveform: if it already has peaks, make
// sure they're cached; if it's missing them but we've seen them this session,
// re-attach from the cache. No-op for non-audio items.
const restoreWaveform = (item: any): void => {
  if (!item || item.type !== 'audio') return;
  if (item.waveform && Array.isArray(item.waveform.peaks) && item.waveform.peaks.length > 0) {
    cacheWaveform(item.uuid, item.waveform);
    return;
  }
  const cached = _waveformCache.get(item.uuid);
  if (cached) item.waveform = cached;
};

// The "anchor" of the current selection — the item a shift-click range
// extends FROM, and the item whose properties the panel shows. Module-scoped
// because the selection state itself is shared across all useProject() calls
// via useState. Not reactive: it's only ever read inside selection handlers.
let selectionAnchorUuid: string | null = null;

// ---- Repair dialog state (module-scoped so it works across all useProject() calls) ----
const repairDialogVisible = ref(false);
const repairDialogIssues  = ref<string[]>([]);
let _repairPromiseResolve: ((confirmed: boolean) => void) | null = null;

// ---- Unsaved-changes dialog state (module-scoped, shared across calls) ----
// Shown when the user tries to leave the current project (New / Open / Close)
// while autosave is off and edits are pending. Resolves the in-flight guard
// promise with the user's choice.
const unsavedDialogVisible = ref(false);
let _unsavedPromiseResolve: ((choice: 'save' | 'discard' | 'cancel') => void) | null = null;

// ---- Delete-selection dialog state (module-scoped, shared across calls) ----
// Shown when a delete is triggered while more than one item is selected, so a
// single trash-button click can't silently wipe the whole selection. The
// keyboard DEL variant omits the "Delete Only" choice (firmer intent).
const deleteDialogVisible = ref(false);
const deleteDialogCount = ref(0);
const deleteDialogName = ref('');
const deleteDialogAllowOnly = ref(true);
// When opened from a specific item's trash button, the UUID "Delete Only"
// should target.
let _deleteOnlyUuid: string | null = null;
// Which delete path the dialog's buttons should take, captured when the dialog
// opens so it can't drift if the selection changes underneath it.
let _deleteContext: 'playlist' | 'cart' = 'playlist';

export const useProject = () => {
  const currentProject = useState<Project | null>('currentProject', () => null);
  // The active/anchor selection is stored as a UUID, not as an object
  // reference. `selectedItem` is then a computed that re-resolves that UUID
  // against the LIVE items tree on every read. This is critical for
  // multi-client correctness: when the server echoes a change back, the items
  // array (or individual item objects) can be rebuilt/replaced, which would
  // leave a cached object reference "orphaned" — detached from the rendered
  // tree. Editing an orphan silently does nothing (the playlist keeps showing
  // the old object, the diff-watcher never sees the change), which is the
  // "I can't change properties again until I reopen the panel" bug. Resolving
  // by UUID means the panel always edits the object that is actually rendered
  // and synced.
  const selectedItemUuid = useState<string | null>('selectedItemUuid', () => null);
  const selectedItem = computed<BaseItem | null>({
    get: () => (selectedItemUuid.value ? findItemByUuid(selectedItemUuid.value) : null),
    set: (item) => { selectedItemUuid.value = item ? (item as BaseItem).uuid : null; },
  });
  const selectedItems = useState<Set<string>>('selectedItems', () => new Set()); // Track multiple selections by UUID
  // Which panel the current selection belongs to. The playlist and cart share
  // `selectedItems` but delete differently (the cart unassigns slots / drops
  // cart-only items rather than removing playlist items), and an item can live
  // in both with the same UUID. The selection handlers stamp this so a global
  // keyboard DEL knows which delete path to take.
  const selectionContext = useState<'playlist' | 'cart'>('selectionContext', () => 'playlist');
  // Whether the properties panel is actually shown. Kept SEPARATE from
  // selectedItem so that plain row/slot clicks can update the active
  // selection (and the panel's contents, when it's open) WITHOUT forcing
  // the panel open on every click. The panel is only opened explicitly via
  // openItemProperties() (the gear button).
  const propertiesPanelOpen = useState<boolean>('propertiesPanelOpen', () => false);
  // NB: activeCues is owned by useAudioEngine (it's the server projection).
  // useProject only clears it on closeProject; we re-use the same useState key.
  const activeCues = useState<Map<string, any>>('activeCues', () => new Map());
  const waveformUpdateKey = useState<number>('waveformUpdateKey', () => 0);

  // ---- Server sync plumbing --------------------------------------------
  // We keep a flag so the watcher can ignore reactivity bursts triggered by
  // hydration from the server (otherwise we'd ping-pong updates).
  const isHydrating = useState<boolean>('useProject.isHydrating', () => false);
  // Counter incremented during continuous drag operations (WaveformTrimmer handle
  // moves, volume slider input). While > 0 the diff-watcher is suppressed so
  // intermediate values are never PATCHed to the server and echoed back as stale
  // item_updated events. Reset to 0 and baselines synced on the first handleSave
  // call after the drag ends.
  const _suppressItemSyncCount = useState<number>('useProject._suppressItemSyncCount', () => 0);
  // Path the server should write to on save. Populated by openProject /
  // createNewProject. Persisted in the document under `server.projectFilePath`
  // by the server itself, so we can read it back on subsequent fetches.
  const projectFilePathRef = useState<string>('useProject.projectFilePath', () => '');
  // Why the last openProject failed: true when the server never answered, so
  // nothing is known about the file.
  const openServerUnreachable = useState<boolean>('useProject.openServerUnreachable', () => false);

  // Bumped every time the client re-hydrates its project from the server.
  // Components that memoise per-project work keyed on name/folderPath can't
  // see a reload of the *same* project (both are unchanged), which is exactly
  // what session recovery does — this counter gives them the edge they need.
  const projectEpoch = useState<number>('useProject.projectEpoch', () => 0);

  // Loading state — set true during open/create/save so the UI can render a
  // loading overlay. `loadingMessage` is the title shown in the overlay.
  const isLoading = useState<boolean>('useProject.isLoading', () => false);
  const loadingMessage = useState<string>('useProject.loadingMessage', () => '');
  const { t } = useLocalization();
  // Background audio-loading progress (polled while the server is still
  // mirroring cues into the engine in a worker thread). loading=false means
  // every audio cue is ready to play.
  const audioLoadingProgress = useState<{ loading: boolean; loaded: number; total: number }>(
    'useProject.audioLoadingProgress',
    () => ({ loading: false, loaded: 0, total: 0 }),
  );
  // Server-owned preview state: at most one item is "being previewed" at a
  // time (DJ pre-listen, on the Preview bus). Empty string = no
  // preview active. The server updates this; the client mirrors it for UI.
  const previewItemUuid = useState<string>('useProject.previewItemUuid', () => '');
  // A "wait before next" in progress (#8): which cue ended, and when (local
  // clock) its end behaviour fires. Server-owned; mirrored from advance_pending.
  const advancePending = useState<{ fromUuid: string; dueAt: number } | null>(
    'useProject.advancePending', () => null);
  // Engine cue ID for the active preview — needed to subscribe to its meter
  // stream and drive the seek bar / playhead time in the preview card.
  const previewCueId = useState<string>('useProject.previewCueId', () => '');

  // ---- Autosave -----------------------------------------------------------
  // By default the project auto-saves to disk on every edit (saveProject() is
  // called all over the app after mutations). The user can turn that off via
  // the header toggle; the preference lives in the project's settings so it
  // persists across reopens. When autosave is off, edit-triggered saves only
  // flag `hasUnsavedChanges` instead of writing the file — the server's
  // in-memory document is still kept current by the granular sync watchers, so
  // only the .liveplay file on disk lags until an explicit save flushes it.
  const hasUnsavedChanges = useState<boolean>('useProject.hasUnsavedChanges', () => false);
  // Autosave is on unless the project explicitly opted out (older projects
  // without the key default to on).
  const autoSaveEnabled = computed<boolean>(
    () => (currentProject.value as any)?.settings?.autoSave !== false,
  );
  const indexDisplayStart = computed<number>(() =>
    normalizeIndexDisplayStart((currentProject.value as any)?.settings?.indexDisplayStart),
  );
  const formatItemIndex = (index?: number[] | null): string =>
    formatDisplayIndexPath(index, indexDisplayStart.value);
  const parseItemIndexInput = (raw: string): number[] =>
    parseDisplayIndexPath(raw, indexDisplayStart.value);

  // True for Windows drive paths (C:\…), POSIX roots (/…) and UNC (\\…).
  const isAbsolutePath = (p: string): boolean =>
    /^[a-zA-Z]:[\\/]/.test(p) || /^[\\/]/.test(p);

  // Resolve a path that we WANT stored relative to the project folder (media/…,
  // waveforms/…) into the absolute path Electron's fs helpers require. Paths
  // are stored relative so the project folder stays fully portable; legacy
  // projects that still hold an absolute path are passed through untouched.
  const resolveProjectPath = (p: string | undefined | null): string => {
    if (!p) return p ?? '';
    if (isAbsolutePath(p)) return p;
    const folder = currentProject.value?.folderPath ?? '';
    return folder ? `${folder}/${p}` : p;
  };

  // ---- Preview controls (delegate to server) ----------------------------
  async function startPreview(itemUuid: string, startSeconds?: number) {
    if (!itemUuid) return;
    const server = useLiveplayServer();
    try {
      const res = await server.startPreview(itemUuid, startSeconds);
      previewItemUuid.value = itemUuid;
      previewCueId.value = (res as any)?.cueId ?? '';
    } catch (e) {
      console.warn('[useProject] startPreview failed:', e);
      // Refresh authoritative state from the server.
      try {
        const s = await server.fetchPreviewState();
        previewItemUuid.value = s.itemUuid || '';
        previewCueId.value = (s as any).cueId ?? '';
      }
      catch { /* ignore */ }
    }
  }
  async function stopPreview() {
    const server = useLiveplayServer();
    try {
      await server.stopPreview();
    } catch { /* ignore */ }
    previewItemUuid.value = '';
    previewCueId.value = '';
  }

  // Force UI update for waveforms
  const triggerWaveformUpdate = () => {
    waveformUpdateKey.value++;
  };

  // Multi-select helpers
  const toggleItemSelection = (uuid: string, isCtrlKey: boolean, isShiftKey: boolean) => {
    if (!currentProject.value) return;
    selectionContext.value = 'playlist';

    if (isShiftKey && selectedItems.value.size > 0) {
      // Shift-click: select range
      const allItems = getAllItemsFlat(currentProject.value.items);
      const lastSelectedUuid = selectionAnchorUuid ?? Array.from(selectedItems.value).pop();
      const lastIndex = allItems.findIndex(item => item.uuid === lastSelectedUuid);
      const currentIndex = allItems.findIndex(item => item.uuid === uuid);

      if (lastIndex !== -1 && currentIndex !== -1) {
        const start = Math.min(lastIndex, currentIndex);
        const end = Math.max(lastIndex, currentIndex);

        for (let i = start; i <= end; i++) {
          selectedItems.value.add(allItems[i].uuid);
        }
      }
    } else if (isCtrlKey) {
      // Ctrl-click: toggle individual item
      if (selectedItems.value.has(uuid)) {
        selectedItems.value.delete(uuid);
      } else {
        selectedItems.value.add(uuid);
      }
    } else {
      // Normal click: select only this item
      selectedItems.value.clear();
      selectedItems.value.add(uuid);
    }

    // Keep `selectedItem` (the panel anchor) in sync with the click so that
    // an OPEN properties panel follows the current selection. The panel's
    // visibility is governed by propertiesPanelOpen, not by selectedItem, so
    // updating this here does NOT pop the panel open on a plain click.
    if (selectedItems.value.size === 0) {
      selectedItem.value = null;
      selectionAnchorUuid = null;
    } else if (selectedItems.value.has(uuid)) {
      // The clicked item is now selected — make it the anchor.
      selectedItem.value = findItemByUuid(uuid);
      selectionAnchorUuid = uuid;
    } else {
      // Ctrl-click that DESELECTED the clicked item — fall back to any
      // remaining selected item as the anchor.
      const remaining = Array.from(selectedItems.value).pop()!;
      selectedItem.value = findItemByUuid(remaining);
      selectionAnchorUuid = remaining;
    }
  };

  // Explicitly open the properties panel for an item (called by Edit buttons)
  const openItemProperties = (uuid: string) => {
    const item = findItemByUuid(uuid);
    if (item) {
      selectedItem.value = item;
      selectionAnchorUuid = uuid;
      // Ensure the item is in selectedItems so batch operations (normalize,
      // trim silence, etc.) in PropertiesPanel target the correct item.
      // Cart Edit buttons don't go through row/header selection, so the set
      // may contain stale playlist UUIDs — clear and select only this item.
      if (!selectedItems.value.has(uuid)) {
        selectedItems.value.clear();
        selectedItems.value.add(uuid);
      }
      propertiesPanelOpen.value = true;
    }
  };

  // Select every item in the playlist (Ctrl+A). The last item becomes the
  // anchor so a subsequent shift-click extends sensibly.
  const selectAllItems = () => {
    if (!currentProject.value) return;
    selectionContext.value = 'playlist';
    // The tab this window shows: Ctrl+A then Delete must not take cues the
    // operator can't see on other tabs.
    const all = getAllItemsFlat(useShowTabs().itemsOnActiveTab.value);
    selectedItems.value.clear();
    for (const it of all) selectedItems.value.add(it.uuid);
    if (all.length > 0) {
      const last = all[all.length - 1];
      selectedItem.value = last;
      selectionAnchorUuid = last.uuid;
    }
  };

  // Show Mode (useUiMode): the live view, where the show can't be edited.
  const inShowMode = () => useState<string>('useUiMode.uiMode').value === 'playback';

  // Get all items as a flat array (for shift-select)
  const getAllItemsFlat = (items?: (AudioItem | GroupItem)[]): BaseItem[] => {
    const src = items ?? currentProject.value?.items ?? [];
    const result: BaseItem[] = [];
    for (const item of src) {
      result.push(item);
      if (item.type === 'group') {
        result.push(...getAllItemsFlat(item.children));
      }
    }
    return result;
  };

  // Get all selected items
  const getSelectedItems = (): BaseItem[] => {
    return Array.from(selectedItems.value)
      .map(uuid => findItemByUuid(uuid))
      .filter(item => item !== null) as BaseItem[];
  };

  // ----------------------------------------------------------------------
  // Clipboard / duplicate operations.
  // ----------------------------------------------------------------------
  // Deep-clone an item (and, for groups, its whole subtree) assigning fresh
  // UUIDs throughout. The `waveform` blob is dropped — it's large read-only
  // server data and will be regenerated from mediaServerPath after the clone
  // is inserted (the playlist's missing-waveform scanner picks it up).
  const cloneItemWithNewIds = (item: any): AudioItem | GroupItem => {
    const clone = JSON.parse(JSON.stringify(_deepToRaw(item)));
    const reassign = (it: any) => {
      it.uuid = uuidv4();
      delete it.waveform;
      // Event ids too: firing feedback is keyed by event id, so a copy sharing
      // its original's ids would flash and report errors for both. The copy
      // says where it came from, so the server gives it the original's own
      // stored credential, not another event's on the same connection (R2-19);
      // the server takes `copiedFrom` off again.
      if (Array.isArray(it.events)) {
        for (const ev of it.events) {
          if (!ev) continue;
          if (ev.id) ev.copiedFrom = ev.id;
          ev.id = uuidv4();
        }
      }
      if (it.type === 'group' && Array.isArray(it.children)) it.children.forEach(reassign);
    };
    reassign(clone);
    return clone as AudioItem | GroupItem;
  };

  // Locate the array (root items or a group's children) that directly
  // contains the given uuid, plus its position within that array.
  const findContainer = (
    uuid: string,
    arr?: (AudioItem | GroupItem)[],
  ): { arr: (AudioItem | GroupItem)[]; i: number } | null => {
    const list = arr ?? currentProject.value?.items ?? [];
    const i = list.findIndex(x => x.uuid === uuid);
    if (i !== -1) return { arr: list, i };
    for (const it of list) {
      if (it.type === 'group') {
        const r = findContainer(uuid, it.children);
        if (r) return r;
      }
    }
    return null;
  };

  // Duplicate the given items in place (each clone inserted right after its
  // original, in the same parent). New selection becomes the clones. Ctrl+D.
  const duplicateItems = (uuids: string[]) => {
    if (!currentProject.value || uuids.length === 0 || inShowMode()) return;
    const newUuids: string[] = [];
    // Every cue after a copy moves down one: a "go to index" pointing at one
    // of them follows it.
    keepingGotoTargets(currentProject.value.items, findItemByIndex, () => {
      // Insert after each original independently. Re-resolving the container for
      // every uuid keeps positions correct even as earlier inserts shift things.
      for (const uuid of uuids) {
        const c = findContainer(uuid);
        if (!c) continue;
        const clone = cloneItemWithNewIds(c.arr[c.i]);
        c.arr.splice(c.i + 1, 0, clone);
        newUuids.push(clone.uuid);
      }
      updateIndices(currentProject.value!.items);
    }, findItemByUuid);
    if (newUuids.length === 0) return;
    selectionContext.value = 'playlist';
    selectedItems.value.clear();
    for (const u of newUuids) selectedItems.value.add(u);
    const last = findItemByUuid(newUuids[newUuids.length - 1]);
    if (last) { selectedItem.value = last; selectionAnchorUuid = last.uuid; }
    saveProject();
  };

  // Copy the given items to the system clipboard as JSON. The payload is
  // wrapped with a type/version marker so paste can recognise it, but it's
  // also just a readable items array so it can be hand-edited / shared.
  const copyItemsToClipboard = async (uuids: string[]): Promise<boolean> => {
    if (!import.meta.client || uuids.length === 0) return false;
    const items = uuids
      .map(uuid => findItemByUuid(uuid))
      .filter((it): it is AudioItem | GroupItem => it !== null)
      .map(it => {
        const raw = _deepToRaw(it);    // strips reactivity + waveform
        return raw;
      });
    if (items.length === 0) return false;
    const payload = { type: 'liveplay/items', version: '2.0.0', items };
    try {
      await navigator.clipboard.writeText(JSON.stringify(payload, null, 2));
      return true;
    } catch (e) {
      console.warn('[useProject] copy to clipboard failed:', e);
      return false;
    }
  };

  // Parse clipboard text into an array of item-like objects. Accepts our
  // wrapped { type:'liveplay/items', items } payload, a bare array of items,
  // or a single item object. Returns [] when the text isn't valid items JSON.
  const parseItemsFromText = (text: string): any[] => {
    let data: any;
    try { data = JSON.parse(text); } catch { return []; }
    let candidates: any[];
    if (data && data.type === 'liveplay/items' && Array.isArray(data.items)) candidates = data.items;
    else if (Array.isArray(data)) candidates = data;
    else if (data && typeof data === 'object') candidates = [data];
    else return [];
    // Keep only things that look like project items.
    return candidates.filter(it =>
      it && typeof it === 'object'
      && (it.type === 'audio' || it.type === 'group')
      && typeof it.displayName === 'string'
    );
  };

  // Paste items from the clipboard into the playlist root (appended). Each
  // pasted item gets fresh UUIDs so it can coexist with the source — even
  // when pasting back into the same project / a different LivePlay instance.
  const pasteItemsFromClipboard = async (): Promise<number> => {
    if (!import.meta.client || !currentProject.value || inShowMode()) return 0;
    let text = '';
    try { text = await navigator.clipboard.readText(); } catch (e) {
      console.warn('[useProject] read clipboard failed:', e);
      return 0;
    }
    const parsed = parseItemsFromText(text);
    if (parsed.length === 0) return 0;
    const newUuids: string[] = [];
    const project = currentProject.value;
    // Pasting onto an earlier tab moves every cue after it down one: a "go to
    // index" pointing at one of them follows it rather than landing on
    // whatever takes its place (F-10).
    keepingGotoTargets(project.items, findItemByIndex, () => {
      for (const it of parsed) {
        const clone = cloneItemWithNewIds(it);
        // Onto the tab this window is showing, wherever it was copied from.
        const tabs = tabsOf(project);
        if (tabs.length > 1) {
          const shown = useState<string | null>('showTabs.activePlaylistTab').value;
          const tabId = tabs.some(tab => tab.id === shown) ? shown! : tabs[0]!.id;
          clone.tabId = tabId;
          project.items.splice(insertIndexForTab(project.items, tabs, tabId), 0, clone);
        } else {
          delete clone.tabId;
          project.items.push(clone);
        }
        newUuids.push(clone.uuid);
      }
      updateIndices(project.items);
    }, findItemByUuid);
    selectionContext.value = 'playlist';
    selectedItems.value.clear();
    for (const u of newUuids) selectedItems.value.add(u);
    const last = findItemByUuid(newUuids[newUuids.length - 1]);
    if (last) { selectedItem.value = last; selectionAnchorUuid = last.uuid; }
    saveProject();
    return newUuids.length;
  };

  // Record a project in the per-client recent-projects history (Electron
  // userData), which backs the File > Open Recent menu. Best-effort and
  // client-only: no-op in the browser / cart window or if the bridge is
  // missing. `projectPath` is the server-filesystem path openProject loads.
  const recordRecentProject = (projectPath: string) => {
    if (!import.meta.client || !projectPath) return;
    try {
      (window as any).electronAPI?.liveplayProjects?.recentAdd?.({
        path:       projectPath,
        name:       currentProject.value?.name ?? '',
        folderPath: currentProject.value?.folderPath ?? '',
      });
    } catch { /* non-fatal */ }
  };

  // ----------------------------------------------------------------------
  // Server-backed project I/O.
  // ----------------------------------------------------------------------
  // Create a new empty project, push it to the server, and ask the server
  // to write the .liveplay file.
  const createNewProject = async (name: string, folderPath: string): Promise<boolean> => {
    isLoading.value = true;
    loadingMessage.value = t('project.creating');
    try {
      const server = useLiveplayServer();
      // Ensure server is reachable; without it we can't actually own state.
      if (!server.connected) {
        try { server.connect(); } catch { /* noop */ }
      }

      const newProject: Project = {
        name,
        // The show-file format (F-08): a 2.6 show, so the server doesn't take
        // it for an older one to upgrade (legacy duck timing, F-07).
        version: '2.6.0',
        // A new show is a new show, wherever it is saved (R2-12): nothing of
        // another show's is carried into it on the server.
        showId: uuidv4(),
        folderPath,
        items: [],
        cartItems: [],
        cartSlotKeys: { ...DEFAULT_CART_SLOT_KEYS },
        cartOnlyItems: [],
        eventConnections: [],
        // No `theme` here (U4): a new show inherits the desk it is being made
        // at, and putting the current colours into a fresh document would be
        // writing a personal preference into a portable file all over again.
        createdAt: new Date().toISOString(),
        lastModified: new Date().toISOString()
      };

      // Server-side: replace document with this fresh shell. Returns the
      // header (items array is empty for a fresh project anyway, so no
      // streaming is needed here).
      isHydrating.value = true;
      try {
        const header = await server.replaceProjectDocument(newProject as any);
        applyServerHeader(header);
      } finally {
        // Wait for Vue to flush watchers (which see isHydrating=true and
        // bail) BEFORE clearing the flag. Setting it false synchronously
        // would lose the race: watchers run in a microtask after this
        // function returns, see isHydrating=false, and echo every change
        // back to the server.
        await nextTick();
        isHydrating.value = false;
      }

      // Install the items diff-watcher (and seed its baseline) so subsequent
      // edits — crucially, audio imports — get pushed to the server live via
      // addProjectItem. The open-project path does this inside streamItemPages,
      // but a freshly created project never streams pages, so without this the
      // watcher was never installed: imported items stayed client-only, the
      // engine never got a cue, and playback logged `PLAY: ?` until a manual
      // save shipped the whole document. See refreshItemsBaselineAfterHydrate.
      refreshItemsBaselineAfterHydrate();
      installItemsWatcherFn();

      // Ask the server to write the file. It joins folderPath/name.liveplay
      // and the server has the document already, so we just say "save here".
      const projectFilePath = `${folderPath}/${name}.liveplay`;
      await server.saveProjectTo(projectFilePath);
      projectFilePathRef.value = projectFilePath;
      recordRecentProject(projectFilePath);
      return true;
    } catch (error) {
      console.error('Error creating project:', error);
      return false;
    } finally {
      isLoading.value = false;
    }
  };

  // Probe the server for a project already in memory and, if there is one,
  // hydrate the client directly into it (no file load, no spinner). Used by
  // the welcome screen on connect: if another client already opened a
  // project, we drop straight into MainWorkspace instead of showing
  // New/Open. Returns true if a project was rejoined.
  const tryRejoinExistingProject = async (): Promise<boolean> => {
    try {
      const server = useLiveplayServer();
      if (!server.connected) {
        try { server.connect(); } catch { /* noop */ }
      }
      const header = await server.fetchProjectHeader();
      if (!header || !header.hasOpenProject) return false;

      isHydrating.value = true;
      try {
        applyServerHeader(header);
      } finally {
        await nextTick();
        isHydrating.value = false;
      }
      if (header.server?.projectFilePath) {
        projectFilePathRef.value = header.server.projectFilePath;
      }

      const { clearCartOnlyItems, addCartOnlyItem } = useCartItems();
      clearCartOnlyItems();
      const cartOnly = currentProject.value?.cartOnlyItems ?? [];
      for (const item of cartOnly) addCartOnlyItem(item);

      void streamItemPages(server, header.itemCount ?? 0);
      void pollLoadingProgress(server);
      return true;
    } catch (e) {
      console.warn('[useProject] tryRejoinExistingProject failed:', e);
      return false;
    }
  };

  // Open an existing project (path is on the server's filesystem).
  // UX flow:
  //   1. POST /api/project/load — server reads the file, kicks off async
  //      engine mirror, and returns the *header* (theme/settings/cart/
  //      itemCount). The full items array is NOT in this payload, so the
  //      round-trip stays cheap regardless of project size.
  //   2. Apply the header → hide the spinner so the workspace shell can
  //      paint (cart slots, theme, project name).
  //   3. Stream item pages from /api/project/items in batches of 100,
  //      yielding to the renderer between pages so the playlist paints
  //      incrementally instead of in one giant tick.
  //   4. The corner AudioLoadProgress banner takes over for the
  //      audio-mirror phase still running on the server.
  const openProject = async (projectFilePath: string): Promise<boolean> => {
    openServerUnreachable.value = false;
    isLoading.value = true;
    loadingMessage.value = t('project.loading');
    try {
      const server = useLiveplayServer();
      if (!server.connected) {
        try { server.connect(); } catch { /* noop */ }
      }

      // (1) Ask the server to load the file. Returns the header.
      let header: any;
      try {
        header = await server.loadProjectFromPath(projectFilePath);
      } catch (e) {
        // fetch throws a TypeError when no answer came at all; a server that
        // answered with a refusal is any other error.
        openServerUnreachable.value = e instanceof TypeError;
        throw e;
      }

      // (1b) If the server detected and auto-repaired corruption, prompt the
      //      user and offer to save the repaired version.
      if (header?.needsRepair) {
        repairDialogIssues.value = Array.isArray(header.repairIssues) ? header.repairIssues : [];
        repairDialogVisible.value = true;
        const confirmed = await new Promise<boolean>(resolve => {
          _repairPromiseResolve = resolve;
        });
        repairDialogVisible.value = false;
        if (confirmed) {
          try { await server.repairProject(); } catch { /* save failure is non-fatal */ }
        }
      }

      // (2) Hide the central spinner IMMEDIATELY — header is enough for
      //     the shell to paint. The items array is empty at this point;
      //     pages are pushed in below.
      isLoading.value = false;

      isHydrating.value = true;
      try {
        applyServerHeader(header);
      } finally {
        await nextTick();
        isHydrating.value = false;
      }
      projectFilePathRef.value = projectFilePath;

      // Restore cart-only items to client-side memory store (used by CartSlot).
      const { clearCartOnlyItems, addCartOnlyItem } = useCartItems();
      clearCartOnlyItems();
      const cartOnly = currentProject.value?.cartOnlyItems ?? [];
      for (const item of cartOnly) addCartOnlyItem(item);

      // (3) Stream pages in the background. Don't await — let the caller
      //     return so the workspace can paint while pages trickle in.
      void streamItemPages(server, header?.itemCount ?? 0);

      // (4) Surface the audio-loading progress as a corner indicator.
      void pollLoadingProgress(server);

      // Record in the per-client recent-projects history (File > Open Recent).
      recordRecentProject(projectFilePath);
      return true;
    } catch (error) {
      console.error('Error opening project:', error);
      return false;
    } finally {
      // Defensive — should already be false at this point on success.
      isLoading.value = false;
    }
  };

  // Stream paged items from the server into currentProject.items. Yields
  // to the renderer between pages via requestAnimationFrame so the
  // playlist paints incrementally rather than blocking on one giant tick.
  // Safe to call multiple times — bails if currentProject becomes null.
  async function streamItemPages(server: any, totalHint: number) {
    // Renderer-wide, not per useProject() call: a resume can start one
    // stream from the project_changed handler and another from the rejoin,
    // and two streams pushing into one project listed every cue twice.
    const mySeq = ++_itemStreamSeq;
    // Until the last page lands, this window holds part of a show: no save
    // may send it (R2-07).
    _itemStreamOpen = mySeq;
    const PAGE = 100;
    let offset = 0;
    try {
      while (true) {
        // Abort if another openProject started, or the project was closed.
        if (mySeq !== _itemStreamSeq) return;
        if (!currentProject.value) return;
        let page: { offset: number; limit: number; total: number; items: any[] };
        try { page = await server.fetchProjectItemsPage(offset, PAGE); }
        catch (e) { console.warn('[useProject] item page fetch failed:', e); return; }

        if (!Array.isArray(page.items) || page.items.length === 0) break;
        if (mySeq !== _itemStreamSeq || !currentProject.value) return;

        // Push under the hydrating flag so the diff-watcher doesn't echo
        // these items right back to the server as "client adds".
        isHydrating.value = true;
        try {
          // Prevent Vue from deeply tracking waveform peaks arrays — they are
          // read-only server data (thousands of floats per item) and making
          // them reactive freezes the UI when the deep watcher is installed.
          // Pages from the server are waveform-less; re-attach any waveform we
          // already cached this session so a project_changed restream (another
          // client reloaded) doesn't blank waveforms we already have.
          for (const it of page.items) {
            if (it?.waveform) it.waveform = markRaw(it.waveform);
            restoreWaveform(it);
          }
          currentProject.value.items.push(...page.items);
          updateIndices(currentProject.value.items);
        } finally {
          // Defer clearing the flag until after Vue flushes its watcher
          // queue — otherwise the items/cartOnly deep watchers run with
          // isHydrating=false and echo the just-pushed page back as a
          // diff (PUT /api/project/document storm).
          await nextTick();
          isHydrating.value = false;
        }

        offset += page.items.length;
        if (offset >= page.total) break;

        // Yield so Vue paints the freshly-pushed rows before we fetch
        // the next page.
        await new Promise<void>(r => {
          if (typeof requestAnimationFrame === 'function') {
            requestAnimationFrame(() => r());
          } else {
            setTimeout(r, 0);
          }
        });
      }
      // One-time repair for projects corrupted by an earlier bug where a
      // cart-only item leaked into the playlist tree (the same uuid ended up
      // in BOTH `cartOnlyItems` and the root `items`, so it rendered twice —
      // once as a cart slot, once as a playlist row). Drop any top-level
      // playlist row whose uuid is a known cart-only item. Done locally and
      // under isHydrating (no granular remove call) so the cart copy is
      // untouched and no item_removed broadcast wipes the cart slot; the next
      // save snapshot persists the cleaned playlist. New projects are
      // unaffected — a cart-only uuid never appears in `items` anymore.
      try {
        const { cartOnlyItems } = useCartItems();
        if (cartOnlyItems.value.size && currentProject.value) {
          const cleaned = currentProject.value.items.filter(
            (it: any) => !cartOnlyItems.value.has(it.uuid),
          );
          if (cleaned.length !== currentProject.value.items.length) {
            isHydrating.value = true;
            currentProject.value.items = cleaned;
            updateIndices(currentProject.value.items);
            await nextTick();
            isHydrating.value = false;
          }
        }
      } catch (e) {
        console.warn('[useProject] cart/playlist dedupe cleanup failed:', e);
      }

      // After streaming completes, refresh the items-diff baseline so the
      // next user edit doesn't get diffed against the empty array we
      // started with (which would push the entire playlist back to the
      // server as "adds"). Then install the items deep-watcher — this is
      // deferred until *now* on purpose. Installing it before pages were
      // streamed would force Vue to walk the growing items array on every
      // push (O(n²)) and is what made large projects feel like they
      // hung for several seconds after opening.
      refreshItemsBaselineAfterHydrate();
      installItemsWatcherFn();
      void totalHint; // currently informational only
    } catch (e) {
      console.warn('[useProject] streamItemPages crashed:', e);
    } finally {
      if (_itemStreamOpen === mySeq) _itemStreamOpen = 0;
    }
  }

  // A header that doesn't list the event connections (a server whose header
  // route predates them, or one that only exposes them on their own route)
  // still has to put them in the document before anything saves it back.
  // Not under isHydrating: no sync watcher looks at this field. A failure
  // leaves it undefined, so saves keep omitting it rather than wiping it.
  const backfillEventConnections = async (epoch: number) => {
    try {
      const list = await useLiveplayServer().fetchEventConnections();
      if (epoch !== projectEpoch.value || !currentProject.value) return;
      if (!currentProject.value.eventConnections) currentProject.value.eventConnections = list;
    } catch {
      // An older server with no events at all: nothing to carry.
    }
  };

  // Apply a header-only response to currentProject. Items array is left
  // empty for streamItemPages() to populate.
  const applyServerHeader = (header: any) => {
    if (!header || typeof header !== 'object') return;
    // The server's path, empty included: keeping the old show's path when it
    // reports none would make the next save write this show over that file.
    if (header.server && typeof header.server === 'object') {
      projectFilePathRef.value = header.server.projectFilePath ?? '';
    }
    const project: Project = {
      name:           header.name ?? 'Untitled',
      version:        header.version ?? '2.6.0',
      // The show's identity, as the server holds it (R2-12).
      showId:         typeof header.showId === 'string' && header.showId ? header.showId : undefined,
      folderPath:     header.folderPath ?? '',
      // Passed through, not asserted: whatever the server says the loaded
      // document is at comes back out on the next save.
      busSchema:      header.busSchema ?? BUS_SCHEMA_VERSION,
      items:          [], // populated by streamItemPages
      cartItems:      header.cartItems ?? [],
      cartSlotKeys:   header.cartSlotKeys ?? { ...DEFAULT_CART_SLOT_KEYS },
      // Both legacy (U4): carried through only so adoptFromProject below can
      // read them as a seed. Nothing in the app reads them for display any
      // more, and neither is written back.
      playbackKeys:   header.playbackKeys,
      cartOnlyItems:  header.cartOnlyItems ?? [],
      // Left undefined when the header doesn't carry it, never defaulted to
      // []: buildDocumentSnapshot omits an undefined list, whereas an empty
      // one sent back on the next save would erase the show's connections.
      eventConnections: Array.isArray(header.eventConnections) ? header.eventConnections : undefined,
      playlistTabs:   header.playlistTabs?.length ? header.playlistTabs : undefined,
      cartPages:      header.cartPages?.length ? header.cartPages : undefined,
      cartPinnedKeys: header.cartPinnedKeys ?? undefined,
      tabLimits:      header.tabLimits ?? undefined,
      // Same rule as eventConnections: undefined, never a default, while the
      // server hasn't said, so a save can't send an empty layout over it.
      remote:         header.remote && typeof header.remote === 'object' ? header.remote : undefined,
      remoteLimits:   header.remoteLimits ?? undefined,
      theme:          header.theme,
      createdAt:      header.createdAt ?? new Date().toISOString(),
      lastModified:   header.lastModified ?? new Date().toISOString(),
    };
    if (header.settings) (project as any).settings = header.settings;
    currentProject.value = project;
    // The unauthenticated half of the U4 migration: a surface that has never
    // chosen a theme or a keymap adopts whatever this document is still
    // carrying, once. A signed-in operator's profile is seeded server-side
    // instead, and this call is a no-op for them — it must not let a file
    // decide what a person's profile says.
    {
      const prefs = usePreferences();
      prefs.adoptFromProject({ ...header, settings: header.settings });
      // ...and the signed-in half: re-read the profile now that a document is
      // open, because that read is what seeds a profile which does not exist
      // yet. On the ordinary startup order — socket up, then File > Open —
      // the connect-time read happened against an empty desk. If a profile
      // already exists this is one cheap GET that changes nothing.
      void prefs.refresh();
    }
    updateIndices(project.items);
    // Signal the reload to per-project memoisation elsewhere. Reopening the
    // same project leaves name and folderPath identical, so this counter is
    // the only edge those consumers can key off.
    projectEpoch.value++;
    if (!project.eventConnections) void backfillEventConnections(projectEpoch.value);
    // A freshly loaded/created project matches its on-disk file.
    hasUnsavedChanges.value = false;
  };

  // Refer to the module-scoped install hooks so streamItemPages and
  // closeProject below can still call them via familiar names. The actual
  // assignment happens once inside the install-once block further down.
  const refreshItemsBaselineAfterHydrate = () => _refreshItemsBaselineAfterHydrate();
  const installItemsWatcherFn   = () => _installItemsWatcherFn?.();
  const uninstallItemsWatcherFn = () => _uninstallItemsWatcherFn?.();

  // Background poll of audio-loading progress. Updates `audioLoadingProgress`
  // until the server reports loading=false, then clears it. Safe to call
  // multiple times — only one poll runs at a time. Bails out fast when the
  // first poll already shows loading=false (e.g. small projects that finish
  // mirroring before the client even asks), avoiding a second HTTP call.
  let progressPolling = false;
  async function pollLoadingProgress(server: any) {
    if (progressPolling) return;
    progressPolling = true;
    try {
      let firstTick = true;
      while (true) {
        let p: { loading: boolean; loaded: number; total: number };
        try { p = await server.fetchProjectProgress(); }
        catch { break; }
        // Skip surfacing tiny loads — if the server's already done on the
        // first tick, there's nothing to show.
        if (firstTick && !p.loading) break;
        firstTick = false;
        audioLoadingProgress.value = p;
        if (!p.loading) break;
        await new Promise(r => setTimeout(r, 400));
      }
    } finally {
      audioLoadingProgress.value = { loading: false, loaded: 0, total: 0 };
      progressPolling = false;
    }
  }


  // Settings that used to live in the show file but belong to the person now
  // (U4). An older project still carries them in this in-memory copy, and
  // sending them back on every save made the server count them as a fresh
  // migration each time — which re-raised the "earlier version" banner after
  // every save. The server reads them once, at load, as the seed for a
  // profile; it has no use for them after that.
  const PERSONAL_SETTING_KEYS = ['meterMode', 'uiScrollToPlaying'] as const;
  const showSettingsOnly = (settings: any) => {
    const out = toJSON(settings);
    if (out && typeof out === 'object') for (const k of PERSONAL_SETTING_KEYS) delete out[k];
    return out;
  };

  // Serialise the in-memory project into the wire shape the server expects.
  // Shared by saveProject (which sends it alongside the target path) and
  // resumeProjectOnServer (which replaces the server's document wholesale).
  const buildDocumentSnapshot = () => {
    if (!currentProject.value) return null;
    return {
      name:          currentProject.value.name,
      version:       currentProject.value.version,
      // Which show this is (R2-12): the server tells "this show saved again"
      // from "another show" by it, not by the folder it is in.
      ...(currentProject.value.showId ? { showId: currentProject.value.showId } : {}),
      folderPath:    currentProject.value.folderPath,
      // Declares which routing era this document comes from. Without it the
      // server cannot tell this save from a pre-bus project being pushed over
      // the loaded one, and takes the migration path — which would wipe the
      // bus list on every ordinary save (D11).
      busSchema:     currentProject.value.busSchema ?? BUS_SCHEMA_VERSION,
      items:         itemsToJSON(currentProject.value.items) ?? [],
      cartItems:     toJSON(currentProject.value.cartItems) ?? [],
      cartSlotKeys:  toJSON((currentProject.value as any).cartSlotKeys),
      cartPinnedKeys: toJSON(currentProject.value.cartPinnedKeys) ?? {},
      // Always sent, as [] when there are none: this snapshot replaces the
      // server's document, and that is how removing the last one is said.
      playlistTabs:  toJSON(currentProject.value.playlistTabs) ?? [],
      cartPages:     toJSON(currentProject.value.cartPages) ?? [],
      // `theme` and `playbackKeys` are deliberately absent (U4). The server
      // drops them on save regardless, so sending them would be this client
      // asserting ownership of values it no longer owns — and R1 is the point
      // of the exercise, not the erasure.
      cartOnlyItems: itemsToJSON(currentProject.value.cartOnlyItems) ?? [],
      settings:      showSettingsOnly((currentProject.value as any).settings),
      // Edited through its own route, but carried here because this snapshot
      // REPLACES the server's document. Omitted (not []) while unknown.
      ...(Array.isArray(currentProject.value.eventConnections)
        ? { eventConnections: toJSON(currentProject.value.eventConnections) }
        : {}),
      // The Remote layout, the same way: its own route, carried because this
      // snapshot replaces the document (a server that restarted gets it back).
      ...(currentProject.value.remote ? { remote: toJSON(currentProject.value.remote) } : {}),
      createdAt:     currentProject.value.createdAt,
      lastModified:  currentProject.value.lastModified,
    };
  };

  // Put the project back onto a server that has forgotten it — the recovery
  // path after the server process restarts mid-session.
  //
  // Order matters, and it's the whole point of this function. Loading the
  // project FILE first is what gives the server its directory context: the
  // project file path, the media root and the waveforms/ sidecar directory are
  // all derived from it, and the waveform pipeline resolves to nothing without
  // them (POST /api/waveform_generate computes its cache dir from
  // project_file_path()). Pushing the in-memory document alone leaves that path
  // empty, which is why a resumed session came back with no waveforms.
  //
  // Unsaved edits live only in the client's copy, so they're captured up front
  // and re-applied afterwards as a document replace — which the server performs
  // without disturbing the project path established by the load.
  const resumeProjectOnServer = async (): Promise<boolean> => {
    if (!currentProject.value) return false;
    const server = useLiveplayServer();
    const path = projectFilePathRef.value;
    try {
      // Mirror the cart-only store into the document first; it's the same
      // pre-serialisation step saveProject does, and skipping it would drop
      // cart slots on the way through.
      const { cartOnlyItems } = useCartItems();
      currentProject.value.cartOnlyItems = Array.from(cartOnlyItems.value.values());
      // Capture before anything reloads — re-hydration overwrites the
      // in-memory project, and unsaved edits exist nowhere else.
      const unsaved = hasUnsavedChanges.value ? buildDocumentSnapshot() : null;

      if (path) await server.loadProjectFromPath(path);
      // Overlay the client's document when the file is stale (unsaved edits) or
      // when there's no file at all — a project that has never been written to
      // disk has only this copy.
      if (unsaved || !path) {
        const doc = unsaved ?? buildDocumentSnapshot();
        if (!doc) return false;
        await server.replaceProjectDocument(doc);
      }

      // Tear the items deep-watcher down before re-hydrating, the same way
      // closeProject does. It would otherwise stay live across the swap and
      // diff every streamed page against the pre-disconnect baseline — a flood
      // of spurious add/remove PATCHes on top of an already busy reconnect.
      // streamItemPages reinstalls it once the pages have landed.
      uninstallItemsWatcherFn();

      // Re-hydrate the client from whatever the server now holds, rather than
      // trusting the pre-disconnect in-memory copy: cue ids are regenerated by
      // the reload, and stale ones would break waveform and meter lookups.
      const ok = await tryRejoinExistingProject();
      if (ok) {
        if (path) projectFilePathRef.value = path;
        // The overlay went to the server's memory, not to disk — the file is
        // still behind, so the unsaved marker has to survive the rejoin.
        if (unsaved) hasUnsavedChanges.value = true;
      }
      return ok;
    } catch (e) {
      console.error('Error resuming project on server:', e);
      return false;
    }
  };

  // The actual network round-trip: build the document snapshot and PUT/POST
  // it to the server. No debouncing, no autosave gating — every path that
  // wants an unconditional save-right-now (the debounce flush below, and the
  // force branch when nothing is currently scheduled) goes through this.
  const doSaveProjectNow = async (): Promise<boolean> => {
    try {
      if (!currentProject.value) return false;
      // Half a show is still arriving (another client just opened one, or
      // this window is resuming): saving now would write the part that has
      // arrived over the whole show's file (R2-07).
      if (_itemStreamOpen !== 0) {
        console.warn('[useProject] save skipped: the show is still loading');
        return false;
      }
      currentProject.value.lastModified = new Date().toISOString();

      const server = useLiveplayServer();
      // Build the authoritative document snapshot the server will persist.
      // The granular per-property watchers SHOULD have kept the server's
      // in-memory copy in sync — but we pass the document explicitly so a
      // missed PATCH (race, debounce, hidden watcher gap) can never leave
      // the file (or the engine) with stale property values.
      // ...except from a detached window, which must send no document at all.
      // Its copy of the project arrived over IPC and can be older than the
      // server's — pushing it back would silently revert whatever the main
      // window has done since. It saves the server's own state instead, which
      // already includes anything this window created (see isSecondaryWindow).
      const docSnapshot = isSecondaryWindow ? undefined : buildDocumentSnapshot();
      const path = projectFilePathRef.value ||
                   `${currentProject.value.folderPath}/${currentProject.value.name}.liveplay`;
      const res = await server.saveProjectTo(path, docSnapshot);
      if (!res?.ok) throw new Error('the server did not save the project');
      hasUnsavedChanges.value = false;
      return true;
    } catch (error) {
      console.error('Error saving project:', error);
      // With autosave on, nobody is watching for this: say so, and let closing
      // the show or the app ask about the edits rather than drop them.
      hasUnsavedChanges.value = true;
      if (useLiveplayServer().connected) useImportNotice().showNotice(t('project.saveFailed'));
      return false;
    }
  };

  // Cancel whatever debounced save is currently scheduled and run it right
  // now, resolving every saveProject() caller that was waiting on that
  // window with the same result. No-op (resolves true without touching the
  // network) when nothing is scheduled — used by project close / app quit,
  // which must guarantee nothing is left behind but shouldn't force a
  // redundant save when there was nothing pending.
  const flushPendingSave = async (): Promise<boolean> => {
    if (_saveDebounceTimer === null) return true;
    clearTimeout(_saveDebounceTimer);
    _saveDebounceTimer = null;
    const waiters = _saveDebounceWaiters;
    _saveDebounceWaiters = [];
    const ok = _saveDebounceShow === showIdentity() ? await doSaveProjectNow() : false;
    for (const w of waiters) w(ok);
    return ok;
  };

  // Drop the save that is waiting, without sending it: the show it was for
  // has gone (another client opened or closed one). Its callers hear false.
  const cancelPendingSave = () => {
    if (_saveDebounceTimer !== null) clearTimeout(_saveDebounceTimer);
    _saveDebounceTimer = null;
    const waiters = _saveDebounceWaiters;
    _saveDebounceWaiters = [];
    for (const w of waiters) w(false);
  };

  // Which show this window holds: its showId, or (from a server that
  // predates showIds) its folder and name.
  const showIdentity = (): string => {
    const p = currentProject.value as any;
    if (!p) return '';
    return p.showId ? `id:${p.showId}` : `path:${p.folderPath ?? ''}|${p.name ?? ''}`;
  };

  // Apply an item change the server already made (an item_updated doc_patch,
  // or a relink it just reported) to this client's copy, without echoing it
  // back. Playlist items and cart-only ones alike: a cart-only item lives in
  // the cart store, which saveProject() copies back into the document, so
  // patching only the document would be undone by the next save. Never takes
  // the waveform: peaks are client-owned (see restoreWaveform).
  const applyServerItemPatch = (uuid: string, patch: Record<string, any> | null | undefined) => {
    const p = currentProject.value;
    if (!p || !uuid) return;
    const incoming = { ...(patch ?? {}) };
    delete incoming.waveform;
    isHydrating.value = true;
    try {
      const find = (arr: any[]): any => {
        for (const it of arr) {
          if (it.uuid === uuid) return it;
          if (it.type === 'group' && Array.isArray(it.children)) {
            const hit = find(it.children);
            if (hit) return hit;
          }
        }
        return null;
      };
      const item = find(p.items ?? []);
      if (item) {
        Object.assign(item, incoming);
        restoreWaveform(item);
      }
      // In place, as every cart edit is: the store holds the document's own
      // objects, and re-setting the same one tells the store it changed.
      const { getCartOnlyItem, updateCartOnlyItem } = useCartItems();
      const cartItem = getCartOnlyItem(uuid);
      if (cartItem) {
        Object.assign(cartItem, incoming);
        restoreWaveform(cartItem);
        updateCartOnlyItem(uuid, cartItem);
      }
      const docCartItem = Array.isArray(p.cartOnlyItems)
        ? p.cartOnlyItems.find((i: any) => i.uuid === uuid) : null;
      if (docCartItem && docCartItem !== cartItem) Object.assign(docCartItem, incoming);
    } finally {
      // As applyDocPatch: let this tick's watchers still see hydrating=true.
      queueMicrotask(() => { isHydrating.value = false; });
    }
  };

  // Save the current project — the server already has the document, it just
  // needs to write to disk.
  //
  // D13: an ordinary (non-forced) call doesn't hit the network directly. It
  // schedules a single trailing 300 ms debounce (module-scoped, so it
  // coalesces calls from every component) and returns a promise that
  // resolves once that debounce actually flushes. `force` bypasses the wait
  // entirely — it flushes synchronously with whatever is already scheduled
  // (or saves immediately if nothing was) so File > Save, the autosave
  // toggle, project close and app quit can never lose an edit to the window.
  const saveProject = async (opts?: { force?: boolean }): Promise<boolean> => {
    if (!currentProject.value) return false;

    // Mirror cart-only items from the client-side memory store back into the
    // project doc. This MUST run synchronously on every call, even when the
    // actual save is debounced or gated off: the doc's cartOnlyItems array is
    // what the items diff-watcher pushes to the server (the playback source
    // of truth), so skipping it leaves a freshly dragged-in cart item
    // unregistered — the engine has no cue for it and play logs "PLAY: ?"
    // until the next save mirrors + syncs it.
    const { cartOnlyItems } = useCartItems();
    currentProject.value.cartOnlyItems = Array.from(cartOnlyItems.value.values());

    // Autosave gating: when the user has turned autosave off, an ordinary
    // edit-triggered save doesn't touch the disk file — we only flag that
    // there are unsaved changes. Explicit saves (File > Save, or toggling
    // autosave) pass { force: true } to bypass this and always persist.
    // The in-memory server sync still happens via the diff-watcher above.
    if (!opts?.force && !autoSaveEnabled.value) {
      hasUnsavedChanges.value = true;
      return true;
    }

    if (opts?.force) {
      return _saveDebounceTimer !== null ? await flushPendingSave() : await doSaveProjectNow();
    }

    if (_saveDebounceTimer) clearTimeout(_saveDebounceTimer);
    const result = new Promise<boolean>((resolve) => { _saveDebounceWaiters.push(resolve); });
    _saveDebounceShow = showIdentity();
    _saveDebounceTimer = setTimeout(() => {
      _saveDebounceTimer = null;
      const waiters = _saveDebounceWaiters;
      _saveDebounceWaiters = [];
      // Another show arrived in the meantime: this save was for the old one.
      if (_saveDebounceShow !== showIdentity()) { for (const w of waiters) w(false); return; }
      void doSaveProjectNow().then(ok => { for (const w of waiters) w(ok); });
    }, 300);
    return result;
  };

  // Toggle autosave on/off. The preference lives in project settings (so it
  // persists across reopens) and is force-saved to disk immediately: turning
  // it OFF would otherwise never write `autoSave: false` to the file, and
  // turning it ON should flush whatever edits accumulated while it was off.
  const setAutoSave = (enabled: boolean) => {
    if (!currentProject.value) return;
    const settings = ((currentProject.value as any).settings ?? {});
    (currentProject.value as any).settings = { ...settings, autoSave: enabled };
    void saveProject({ force: true });
  };

  // Close the current project — clears local state AND tells the server to
  // unload its in-memory document so we land back on the welcome screen
  // (where the user can pick New or Open).
  const closeProject = async () => {
    // D13: flush any whole-document save still sitting in the 300 ms
    // debounce window before tearing the project down. Without this, an
    // edit made just before New / Open / Close (autosave on, so
    // confirmUnsavedChanges() doesn't see it as "unsaved") would have its
    // scheduled save silently dropped once currentProject is nulled below.
    // No-op when nothing is pending.
    try { await flushPendingSave(); }
    catch (e) { console.warn('[useProject] closeProject flush failed:', e); }

    forgetProjectLocally();

    // Ask the server to drop its in-memory project too. If we don't do this,
    // tryRejoinExistingProject() on the welcome screen would immediately
    // pull the user right back into the project we just dismissed.
    try {
      const server = useLiveplayServer();
      if (server.connected) {
        await server.closeProjectOnServer();
      }
    } catch (e) {
      console.warn('[useProject] closeProjectOnServer failed:', e);
    }
  };

  // This window's half of closing a show: what it holds goes, the server's
  // is left alone. Also what happens when another client closes the show.
  const forgetProjectLocally = () => {
    // Tear down the items deep-watcher before nulling the project so the
    // null assignment doesn't trigger one last (now meaningless) sync.
    // The watcher is re-installed by streamItemPages when the next
    // project is opened.
    uninstallItemsWatcherFn();
    _itemStreamSeq++;   // any stream still running belongs to the old show
    _itemStreamOpen = 0;
    cancelPendingSave();   // and so does any save still waiting (R2-07)

    currentProject.value = null;
    selectedItem.value = null;
    selectedItems.value.clear();
    selectionAnchorUuid = null;
    propertiesPanelOpen.value = false;
    activeCues.value.clear();
    projectFilePathRef.value = '';
    _autoProcessPendingUuids.clear();
    _waveformCache.clear();

    // Clear cart-only items from memory
    const { clearCartOnlyItems } = useCartItems();
    clearCartOnlyItems();

    // Let the Electron main process know the project closed so it can
    // re-grey-out the "Export Project" menu item etc. The watch() in
    // MainWorkspace only fires on project *changes* (and skips null), so
    // without this nudge the menu would stay "open" forever once a
    // project had been opened.
    try {
      if (import.meta.client && (window as any).electronAPI?.syncProjectData) {
        (window as any).electronAPI.syncProjectData(null);
      }
    } catch { /* noop */ }
  };

  // Update item indices recursively
  const updateIndices = (items: (AudioItem | GroupItem)[], parentIndex: number[] = []): void => {
    items.forEach((item, i) => {
      item.index = [...parentIndex, i];
      if (item.type === 'group') {
        updateIndices(item.children, item.index);
      }
    });
  };

  // Add an item to the project (local mutation; sync watcher will push).
  const addItem = (item: AudioItem | GroupItem, parentIndex?: number[]) => {
    if (!currentProject.value) return;

    // If this is a brand-new audio item (no waveform yet), mark it so the
    // waveform_ready handler knows it should run auto-process once.
    if (item.type === 'audio' && !(item as AudioItem).waveform) {
      _autoProcessPendingUuids.add(item.uuid);
    }

    if (parentIndex && parentIndex.length > 0) {
      const parent = findItemByIndex(parentIndex);
      if (parent && parent.type === 'group') {
        parent.children.push(item);
        updateIndices(parent.children, parentIndex);
      }
    } else {
      // Onto the tab this window is showing, keeping `items` in tab order.
      const project = currentProject.value;
      const tabs = tabsOf(project);
      if (tabs.length > 1) {
        const shown = useState<string | null>('showTabs.activePlaylistTab').value;
        const tabId = tabs.some(tab => tab.id === shown) ? shown! : tabs[0]!.id;
        item.tabId = tabId;
        // An earlier tab: every cue after it moves down one, and a "go to
        // index" pointing at one of them follows it (F-10).
        keepingGotoTargets(project.items, findItemByIndex, () => {
          project.items.splice(insertIndexForTab(project.items, tabs, tabId), 0, item);
          updateIndices(project.items);
        }, findItemByUuid);
      } else {
        project.items.push(item);
        updateIndices(project.items);
      }
    }
  };

  // Allow external callers (e.g. CartSlot) to mark a UUID for one-shot
  // auto-processing when its waveform arrives.
  const markPendingAutoProcess = (uuid: string) => {
    _autoProcessPendingUuids.add(uuid);
  };

  // Check whether a UUID is pending auto-process and consume the mark
  // atomically. Returns true only when the item was marked AND removes it
  // so it can never be processed twice (handles both the waveform_ready
  // and generateWaveformAsync code paths).
  const consumePendingAutoProcess = (uuid: string): boolean => {
    if (!_autoProcessPendingUuids.has(uuid)) return false;
    _autoProcessPendingUuids.delete(uuid);
    return true;
  };

  // Remove an item
  const removeItem = (uuid: string) => {
    if (!currentProject.value) return;
    // The cues after it move up one: a "go to index" pointing at one of them
    // follows it rather than landing on whatever takes its place.
    keepingGotoTargets(currentProject.value.items, findItemByIndex,
                       () => removeItemNow(uuid), findItemByUuid);
  };

  const removeItemNow = (uuid: string) => {
    if (!currentProject.value) return;

    const removeFromArray = (items: (AudioItem | GroupItem)[]): boolean => {
      const index = items.findIndex(item => item.uuid === uuid);
      if (index !== -1) {
        items.splice(index, 1);
        updateIndices(items);
        return true;
      }

      for (const item of items) {
        if (item.type === 'group') {
          if (removeFromArray(item.children)) {
            updateIndices(item.children, item.index);
            return true;
          }
        }
      }
      return false;
    };

    removeFromArray(currentProject.value.items);
    selectedItems.value.delete(uuid);
    if (selectedItem.value?.uuid === uuid) {
      selectedItem.value = null;
    }
  };

  // Remove the given items from the CART: drop any cart-only entry and unassign
  // every slot that references them. This does NOT touch the playlist (an item
  // can be in both); it mirrors CartSlot's single-slot delete for a batch.
  const deleteCartItems = (uuids: string[]) => {
    if (!currentProject.value || uuids.length === 0) return;
    const { removeCartOnlyItem, getCartOnlyItem } = useCartItems();
    const targets = new Set(uuids);
    // A detached cart window or page pop-out has no sync watcher of its own:
    // tell the server here, or the delete lives only in this window.
    if (isSecondaryWindow) {
      const server = useLiveplayServer();
      for (const ci of currentProject.value.cartItems) {
        if (targets.has(ci.itemUuid)) void server.clearCartSlot(ci.slot).catch(() => {});
      }
      for (const u of uuids) {
        if (getCartOnlyItem(u)) void server.removeProjectItem(u).catch(() => {});
      }
    }
    for (const u of uuids) {
      removeCartOnlyItem(u);
      selectedItems.value.delete(u);
    }
    currentProject.value.cartItems = currentProject.value.cartItems
      .filter((ci: any) => !targets.has(ci.itemUuid));
    if (selectedItem.value && targets.has(selectedItem.value.uuid)) selectedItem.value = null;
    saveProject();
  };

  // Remove every selected item via the path appropriate to where the selection
  // lives. Playlist deletes pull items from the tree; cart deletes only
  // unassign slots. The set is snapshotted first because both paths mutate it.
  const deleteSelection = (context: 'playlist' | 'cart' = selectionContext.value) => {
    const uuids = Array.from(selectedItems.value);
    if (context === 'cart') {
      deleteCartItems(uuids);
    } else {
      for (const u of uuids) removeItem(u);
      saveProject();
    }
    selectedItems.value.clear();
    selectedItem.value = null;
  };

  // Entry point from an item's trash button. When the clicked item is part of
  // a multi-selection, open the confirm dialog and return true so the caller
  // leaves the deletion to the dialog. Returns false for the simple
  // single-item case, which the caller handles itself. `context` reflects which
  // panel the button lives in (cart vs playlist).
  const requestDeleteFromButton = (uuid: string, context: 'playlist' | 'cart' = 'playlist'): boolean => {
    if (selectedItems.value.has(uuid) && selectedItems.value.size > 1) {
      _deleteOnlyUuid = uuid;
      _deleteContext = context;
      deleteDialogName.value = findItemByUuid(uuid)?.displayName ?? '';
      deleteDialogCount.value = selectedItems.value.size;
      deleteDialogAllowOnly.value = true;
      deleteDialogVisible.value = true;
      return true;
    }
    return false;
  };

  // Entry point from the keyboard DEL key. A single selected item is removed
  // outright; a multi-selection opens the confirm dialog without the "Delete
  // Only" choice. The active selectionContext decides playlist vs cart.
  const requestDeleteFromKeyboard = (): boolean => {
    // Show Mode is for running the show: nothing is deleted from it.
    if (inShowMode()) return false;
    const size = selectedItems.value.size;
    if (size === 0) return false;
    if (size === 1) {
      deleteSelection(selectionContext.value);
      return true;
    }
    _deleteOnlyUuid = null;
    _deleteContext = selectionContext.value;
    deleteDialogName.value = '';
    deleteDialogCount.value = size;
    deleteDialogAllowOnly.value = false;
    deleteDialogVisible.value = true;
    return true;
  };

  const deleteDialogConfirmAll = () => {
    deleteDialogVisible.value = false;
    deleteSelection(_deleteContext);
  };
  const deleteDialogConfirmOnly = () => {
    deleteDialogVisible.value = false;
    if (_deleteOnlyUuid) {
      if (_deleteContext === 'cart') deleteCartItems([_deleteOnlyUuid]);
      else { removeItem(_deleteOnlyUuid); saveProject(); }
    }
    _deleteOnlyUuid = null;
  };
  const deleteDialogCancel = () => {
    deleteDialogVisible.value = false;
    _deleteOnlyUuid = null;
  };

  // Find item by UUID
  const findItemByUuid = (uuid: string): AudioItem | GroupItem | null => {
    if (!currentProject.value) return null;

    const search = (items: (AudioItem | GroupItem)[]): AudioItem | GroupItem | null => {
      for (const item of items) {
        if (item.uuid === uuid) return item;
        if (item.type === 'group') {
          const found = search(item.children);
          if (found) return found;
        }
      }
      return null;
    };

    const found = search(currentProject.value.items);
    if (found) return found;

    const { getCartOnlyItem } = useCartItems();
    return getCartOnlyItem(uuid);
  };

  // Find item by index
  const findItemByIndex = (index: number[]): AudioItem | GroupItem | null => {
    if (!currentProject.value) return null;

    let items: (AudioItem | GroupItem)[] = currentProject.value.items;
    let currentItem: AudioItem | GroupItem | null = null;

    for (let depth = 0; depth < index.length; depth++) {
      const idx = index[depth]!;
      // A path is only good if every step is a real position. Cart-only items
      // carry [-1, slot], and "the next index" of one of those is [-1, slot+1]:
      // items[-1] is undefined, and reading .type off it threw inside every
      // playlist row's render, which is what emptied the playlist once a
      // cart-only sound was playing alongside others.
      if (!Number.isInteger(idx) || idx < 0 || idx >= items.length) return null;
      currentItem = items[idx]!;
      if (currentItem.type === 'group') {
        items = currentItem.children;
      } else if (depth < index.length - 1) {
        // An audio item has no children; a longer path points at nothing.
        return null;
      }
    }

    return currentItem;
  };

  // Move item
  const moveItem = (fromIndex: number[], toIndex: number[]) => {
    if (!currentProject.value) return;

    const item = findItemByIndex(fromIndex);
    if (!item) return;
    const project = currentProject.value;

    // Out and back in as one change: every "go to index" follows its cue
    // (R2-04). removeItem's own remap is overwritten by this one.
    keepingGotoTargets(project.items, findItemByIndex, () => {
      removeItemNow(item.uuid);
      if (toIndex.length === 1) {
        project.items.splice(toIndex[0], 0, item);
        updateIndices(project.items);
      } else {
        const parentIndex = toIndex.slice(0, -1);
        const parent = findItemByIndex(parentIndex);
        if (parent && parent.type === 'group') {
          parent.children.splice(toIndex[toIndex.length - 1], 0, item);
          updateIndices(parent.children, parentIndex);
        }
      }
    }, findItemByUuid);
  };

  // ----------------------------------------------------------------------
  // Local→server sync. Targeted watchers per top-level section, so settings
  // / theme changes don't pay the cost of walking the entire items tree.
  // ----------------------------------------------------------------------
  const toJSON = (v: any): any => v == null ? null : JSON.parse(JSON.stringify(v));
  const stableJson = (v: any): string => JSON.stringify(v ?? null);

  // Serialise items while stripping the `waveform` field (large read-only
  // server blobs that must never be diff'd or pushed back).
  //
  // Uses toRaw() to bypass Vue's reactive proxy before traversing — this
  // avoids triggering Vue's track() getter on every property access, which
  // was the main cause of the multi-second UI freeze when serialising a large
  // project (JSON.stringify on a reactive object calls track() for every
  // property, adding ~1ms per item × 87 items = ~900ms of overhead alone).
  const _deepToRaw = (v: any): any => {
    const r = toRaw(v);
    if (r === null || typeof r !== 'object') return r;
    if (Array.isArray(r)) return r.map(_deepToRaw);
    const out: Record<string, any> = {};
    for (const k of Object.keys(r)) {
      if (k === 'waveform') continue;
      out[k] = _deepToRaw(r[k]);
    }
    return out;
  };
  const itemsToJSON = _deepToRaw;

  // Detached windows (cart player, mixer) receive a one-shot copy of the
  // project over IPC rather than owning it. Installing the sync watchers there
  // would diff that copy against itself and push phantom edits to the server,
  // so every secondary window opts out.
  if (import.meta.client && !_syncWatchersInstalled && !isSecondaryWindow) {
    _syncWatchersInstalled = true;
    // Per-section debounced sync timers.
    let itemsTimer:    ReturnType<typeof setTimeout> | null = null;
    let cartTimer:     ReturnType<typeof setTimeout> | null = null;
    let settingsTimer: ReturnType<typeof setTimeout> | null = null;
    // The show those timers' edits belong to.
    let pendingSyncEpoch = -1;
    // Settles once every new cue in the diffs started so far is on the server.
    // Only the adds: a diff's later per-item updates can take seconds.
    let itemAddsSent: Promise<unknown> = Promise.resolve();
    // Diff baselines per section. Each is a plain (proxy-stripped) snapshot
    // of the section as it last left this client. Reset on hydrate.
    let lastItems:    any = null;
    let lastCart:     any = null;
    let lastCartOnly: any = null;
    let lastSettings: any = null;

    // F-31: an edit in progress (a fader or handle being dragged) holds the
    // items sync off until it ends. A patch from another client landing in
    // the meantime re-captures the baselines from what's on screen, which
    // already includes the drag, so the end of the drag found nothing to send
    // and the server kept the old value. So, during a batch, an item the
    // patch didn't touch keeps its old baseline here, for the diff at the end
    // of the batch to compare against.
    const remoteTouched = new Set<string>();
    const batchOverrides = new Map<string, any>();
    const ownFields = (it: any) =>
      (it ? { ...it, index: undefined, ...(it.type === 'group' ? { children: undefined } : {}) } : it);

    // After hydrate, capture per-section baselines so the per-section
    // watchers don't fire spuriously on the assignment.
    const captureBaselines = () => {
      const p = currentProject.value;
      const before = _suppressItemSyncCount.value > 0 && lastItems
        ? flatten(lastItems, lastCartOnly) : null;
      // Strip waveform peaks from the items baseline — they are large
      // read-only server blobs that must never be included in the diff.
      lastItems    = itemsToJSON(p?.items);
      lastCart     = toJSON(p?.cartItems);
      lastCartOnly = itemsToJSON(p?.cartOnlyItems);
      lastSettings = toJSON((p as any)?.settings);
      if (before) {
        for (const [uuid, now] of flatten(lastItems, lastCartOnly)) {
          const was = before.get(uuid);
          if (!was || remoteTouched.has(uuid) || batchOverrides.has(uuid)) continue;
          if (stableJson(ownFields(was.item)) !== stableJson(ownFields(now.item))) {
            batchOverrides.set(uuid, was.item);
          }
        }
      }
      remoteTouched.clear();
    };
    watch(isHydrating, (h) => { if (!h) captureBaselines(); });
    // Expose a refresh hook for streamItemPages — after it finishes
    // pushing all pages, the items baseline needs to reflect the
    // *streamed* items, otherwise the next user edit will be diffed
    // against the empty array we started with and re-push the whole
    // playlist as "client adds".
    _refreshItemsBaselineAfterHydrate = captureBaselines;
    _captureBaselinesFn = captureBaselines;

    const server = () => useLiveplayServer();

    // ---- Inbound doc_patch handler (multi-client mirror) ----
    // Helper that finds an item anywhere in the items tree.
    const findItemAndParent = (
      uuid: string,
    ): { item: any; parent: any[] | null } | null => {
      const p = currentProject.value;
      if (!p) return null;
      const search = (arr: any[], parent: any[] | null): any => {
        for (const it of arr) {
          if (it.uuid === uuid) return { item: it, parent: parent ?? arr };
          if (it.type === 'group' && Array.isArray(it.children)) {
            const r = search(it.children, it.children);
            if (r) return r;
          }
        }
        return null;
      };
      return search(p.items, p.items);
    };

    // Applying a patch ends by re-capturing the baselines from what's on screen,
    // which would mark an edit still waiting on its debounce as already sent, so
    // it would never reach the server. With autosave off nothing else carries
    // it: a short imported file's waveform_ready lands inside that window, and
    // the cue then appeared in the playlist but had no cue in the engine. So
    // send what's waiting first. Each sync snapshots and rotates its baseline
    // synchronously, before its first await, so it can't pick up the patch.
    const flushPendingSync = () => {
      if (isHydrating.value || pendingSyncEpoch !== projectEpoch.value) return;
      if (itemsTimer) runItemsDiff().catch(e => console.warn('[useProject] items flush failed:', e));
      if (cartTimer) { clearTimeout(cartTimer); cartTimer = null; void syncCart(); }
      if (settingsTimer) { clearTimeout(settingsTimer); settingsTimer = null; void syncSettings(); }
    };

    const applyDocPatch = (patch: any) => {
      const p = currentProject.value;
      if (!p) return;
      const op = patch?.op;
      // Not for a new show: what's waiting belongs to the one being replaced.
      if (op !== 'project_changed') flushPendingSync();
      // During an edit batch, what this patch changes is the other client's,
      // not ours to send (F-31).
      if (_suppressItemSyncCount.value > 0 && typeof patch?.uuid === 'string') remoteTouched.add(patch.uuid);
      // All patch application happens under isHydrating so the local
      // diff-watcher doesn't echo these back to the server as fresh edits.
      isHydrating.value = true;
      try {
        switch (op) {
          case 'item_added': {
            if (patch.item?.waveform) patch.item.waveform = markRaw(patch.item.waveform);
            // The item may have arrived without peaks (server strips them, and
            // a reorder is a remove+re-add). Re-attach the cached waveform so a
            // moved/re-synced item doesn't render blank.
            restoreWaveform(patch.item);
            // Cart-only items belong to the cart store, never the playlist —
            // routing them here keeps the two lists separate (a cart-only add
            // must not surface as a duplicate playlist row on any client,
            // including the originating one).
            if (patch.cartOnly) {
              const { getCartOnlyItem, addCartOnlyItem } = useCartItems();
              if (getCartOnlyItem(patch.uuid)) return; // already have it (originating client / dup)
              addCartOnlyItem(patch.item);
              if (!Array.isArray(p.cartOnlyItems)) p.cartOnlyItems = [];
              if (!p.cartOnlyItems.some((i: any) => i.uuid === patch.uuid)) {
                p.cartOnlyItems.push(patch.item);
              }
              return;
            }
            // Skip if we already have this uuid (originating client).
            const existing = findItemAndParent(patch.uuid);
            if (existing) return;
            const parentUuid = patch.parentUuid || '';
            if (!parentUuid) {
              p.items.push(patch.item);
              updateIndices(p.items);
            } else {
              const parentHit = findItemAndParent(parentUuid);
              if (parentHit?.item?.type === 'group') {
                parentHit.item.children.push(patch.item);
                updateIndices(parentHit.item.children, parentHit.item.index);
              }
            }
            break;
          }
          case 'item_updated': {
            // The waveform is client/worker-owned: its peaks are generated
            // locally and deliberately stripped from every sync payload, so
            // the server's echo of an item carries `waveform: null`. Applying
            // that here would wipe the locally-loaded waveform on EVERY
            // property edit (the diff-watcher PATCHes the item → the server
            // broadcasts item_updated right back). applyServerItemPatch never
            // lets a server patch touch the local waveform, and restores it
            // from the session cache if it somehow went missing.
            applyServerItemPatch(patch.uuid, patch.patch);
            break;
          }
          case 'item_removed': {
            server().invalidateWaveformCache(patch.uuid);
            // Drop any cart-only copy too (an item removed on another client
            // must also vanish from this client's cart store / array).
            const { getCartOnlyItem, removeCartOnlyItem } = useCartItems();
            if (getCartOnlyItem(patch.uuid)) {
              removeCartOnlyItem(patch.uuid);
              if (Array.isArray(p.cartOnlyItems)) {
                const ci = p.cartOnlyItems.findIndex((x: any) => x.uuid === patch.uuid);
                if (ci >= 0) p.cartOnlyItems.splice(ci, 1);
              }
            }
            const hit = findItemAndParent(patch.uuid);
            if (!hit || !hit.parent) return;
            const idx = hit.parent.findIndex((x: any) => x.uuid === patch.uuid);
            if (idx >= 0) hit.parent.splice(idx, 1);
            updateIndices(p.items);
            break;
          }
          case 'items_reordered': {
            const parentUuid = patch.parentUuid || '';
            const uuids: string[] = Array.isArray(patch.uuids) ? patch.uuids : [];
            const target = parentUuid
              ? findItemAndParent(parentUuid)?.item?.children
              : p.items;
            if (!Array.isArray(target)) return;
            const byUuid = new Map(target.map((x: any) => [x.uuid, x]));
            const reordered: any[] = [];
            for (const u of uuids) {
              const it = byUuid.get(u);
              if (it) reordered.push(it);
            }
            // Append anything we didn't see in the patch (defensive).
            for (const it of target) {
              if (!uuids.includes(it.uuid)) reordered.push(it);
            }
            target.splice(0, target.length, ...reordered);
            updateIndices(p.items);
            break;
          }
          case 'cart_slot_set': {
            const slot = patch.slot;
            const uuid = patch.itemUuid;
            if (typeof slot !== 'number' || !uuid) return;
            const existing = (p.cartItems ?? []).findIndex((c: any) => c.slot === slot);
            const next: CartItem = { slot, itemUuid: uuid, index: [-1, slot] };
            if (existing >= 0) p.cartItems[existing] = next;
            else p.cartItems.push(next);
            break;
          }
          case 'cart_slot_cleared': {
            const slot = patch.slot;
            if (typeof slot !== 'number') return;
            p.cartItems = (p.cartItems ?? []).filter((c: any) => c.slot !== slot);
            break;
          }
          case 'cart_keys_changed': {
            // Every client, the one that changed them included, adopts the
            // server's checked copy (F-03).
            if (patch.cartSlotKeys && typeof patch.cartSlotKeys === 'object') {
              (p as any).cartSlotKeys = patch.cartSlotKeys;
            }
            if (patch.cartPinnedKeys && typeof patch.cartPinnedKeys === 'object') {
              p.cartPinnedKeys = patch.cartPinnedKeys;
            }
            break;
          }
          // `theme_patched` is gone with U4 — see PATCH /api/project/theme.
          // The equivalent now is `prefs_changed`, handled by usePreferences,
          // and it reaches only the sessions belonging to the same person.
          case 'settings_patched': {
            if (patch.settings && typeof patch.settings === 'object') {
              (p as any).settings = { ...(p as any).settings, ...patch.settings };
            }
            break;
          }
          case 'waveform_ready': {
            const target = findItemByUuid(patch.item_uuid);
            if (target && target.type === 'audio') {
              const duration: number = (patch.duration_ms ?? 0) / 1000;
              // Every source channel, not just the left one (#47).
              const built = buildWaveformFromChannels(patch.channels, duration);
              const peaks: number[] = built?.peaks ?? [];
              if (peaks.length > 0) {
                // Distinguish a brand-new item's FIRST waveform from a
                // REGENERATION of an item we've already seen peaks for this
                // session. A regen fires whenever something re-requests the
                // waveform (e.g. a re-sync that transiently dropped the local
                // peaks — which is exactly what auto-trim / auto-volume trigger).
                // On a regen we must ONLY refresh the peak data — never touch the
                // user's duration / in-out points / volume — otherwise the edit
                // snaps back the instant the waveform returns (the "~1s revert"
                // bug). We key off the session waveform cache rather than the
                // live item, because the live item's `waveform` may have just
                // been transiently dropped (which is what caused the re-request);
                // the cache is only cleared on item removal / project change.
                const hadWaveform = _waveformCache.has(patch.item_uuid);
                const AUTO_FIELDS = ['duration', 'inPoint', 'outPoint', 'volume', 'startNextTime'];
                const beforeAuto = AUTO_FIELDS.map(k => (target as any)[k]);

                (target as any).waveform = markRaw(built!);
                // Seed the session cache so this waveform survives later
                // server re-syncs that strip it.
                cacheWaveform(patch.item_uuid, (target as any).waveform);

                if (!hadWaveform && duration > 0) {
                  // First waveform for this item this session: initialise duration.
                  (target as any).duration = duration;
                  // Only initialise outPoint for a genuinely brand-new item.
                  // `_waveformCache` is in-memory only and starts empty on every
                  // reload, so `!hadWaveform` is ALSO true for an existing,
                  // already-trimmed item whose waveform just happens to be the
                  // first this fresh session has seen — without this check that
                  // reload would stomp its real, already-hydrated outPoint back
                  // to full duration the instant the waveform arrives (in-point
                  // is never touched here, which is why only out-points were
                  // reverting). The item's own outPoint — hydrated from the
                  // project file before this patch ever arrives — is the
                  // persistent signal the session cache can't provide.
                  if (!(target as any).outPoint) {
                    (target as any).outPoint = duration;
                  }
                }

                // Auto-process (trim silence + normalise) only for items that
                // were just added in this session AND are receiving their first
                // waveform — never for items restored from the saved project
                // file, and never on a regeneration (which would overwrite the
                // user's just-applied trim/volume). The pending mark is consumed
                // either way so a lingering flag can't fire on a later regen.
                if (_autoProcessPendingUuids.has(patch.item_uuid)) {
                  _autoProcessPendingUuids.delete(patch.item_uuid);
                  if (!hadWaveform) {
                    const settings = (currentProject.value as any)?.settings;
                    if (!settings?.disableAutoVolumeAndTrim) {
                      const targetDb: number = settings?.outputTargetLevels?.autoVolumeTargetDb ?? -23;
                      applyAutoProcessing(target as AudioItem, targetDb);
                    }
                    // Re-anchor the import-default start-next marker to the
                    // final (possibly auto-trimmed) out point.
                    anchorStartNextMarker(target as AudioItem);

                    // A local edit made while applying a server patch, so the
                    // baseline absorbs it: send it, or the screen shows a trim
                    // and level the engine never got. After the cue's own add,
                    // which may still be on its way.
                    const autoPatch = Object.fromEntries(AUTO_FIELDS
                      .filter((k, i) => (target as any)[k] !== beforeAuto[i])
                      .map(k => [k, (target as any)[k]]));
                    if (Object.keys(autoPatch).length) {
                      const uuid = patch.item_uuid;
                      void itemAddsSent
                        .then(() => server().updateProjectItem(uuid, autoPatch))
                        .catch(e => console.warn('[useProject] auto-process sync failed:', e))
                        // The import's own save went out before this trim.
                        .then(() => saveProject());
                    }
                  }
                }
                triggerWaveformUpdate();
              }
            }
            break;
          }
          case 'waveform_failed':
            // Server couldn't decode the file — nothing to do on the client.
            break;
          case 'next_item_set':
            // Handled in useAudioEngine.onDocPatch — server-authoritative.
            break;
          case 'master_gain_changed':
            // Handled in useAudioEngine.onDocPatch.
            break;
          case 'event_connections_changed': {
            // Every client, the one that saved included, adopts the server's
            // list here: it is what this client's next whole-document save
            // will carry back.
            if (Array.isArray(patch.connections)) p.eventConnections = patch.connections;
            break;
          }
          case 'event_fired':
            // Handled in useEvents (feedback only, nothing in the document).
            break;
          case 'remote_layout_changed': {
            // Every client, the one that saved included, adopts the server's
            // cleaned layout: it is what the next whole-document save carries.
            if (patch.remote && typeof patch.remote === 'object') p.remote = patch.remote;
            break;
          }
          case 'remote_levels':
            // Handled in useRemote (live fader values, nothing in the document).
            break;
          case 'tabs_changed': {
            // Our own edit is still waiting to go: this echo is older than
            // what's on screen, and would rewind it.
            if (useState<boolean>('showTabs.localEditPending').value) break;
            if (Array.isArray(patch.playlistTabs)) {
              p.playlistTabs = patch.playlistTabs.length ? patch.playlistTabs : undefined;
            }
            if (Array.isArray(patch.cartPages)) {
              p.cartPages = patch.cartPages.length ? patch.cartPages : undefined;
            }
            break;
          }
          case 'preview_started': {
            previewItemUuid.value = patch.itemUuid || '';
            previewCueId.value = patch.cueId || '';
            break;
          }
          case 'preview_stopped': {
            previewItemUuid.value = '';
            previewCueId.value = '';
            break;
          }
          case 'advance_pending': {
            // `patch`, not `msg`: there is no `msg` here, and the ReferenceError
            // meant the "Next in" countdown never showed (F-15).
            const from = typeof patch.fromUuid === 'string' ? patch.fromUuid : '';
            advancePending.value = from
              ? { fromUuid: from, dueAt: Date.now() + (Number(patch.dueInMs) || 0) }
              : null;
            break;
          }
          case 'project_changed': {
            // A save this window had waiting was for the show that has just
            // been replaced: it must never be sent over the new one (R2-07).
            cancelPendingSave();
            // New project → all cached waveforms are invalid.
            server().invalidateWaveformCache();
            // A new project was loaded server-side by some other client.
            // Refetch header + restream items. isHydrating is reset to false
            // by the outer finally before the async fetch resolves, so we must
            // re-set it around applyServerHeader to prevent the fallback
            // watcher from echoing the new header back as a PUT (which would
            // create an infinite project_changed loop).
            void (async () => {
              try {
                const header = await server().fetchProjectHeader();
                if (!header) return;
                // Another client closed the show: close it here too, rather
                // than sit in an empty "Untitled" that still has the old file
                // to save over.
                // (A new show not yet saved has no file and no cues either,
                // but it names its folder.)
                if (!header.hasOpenProject && !header.folderPath) {
                  if (currentProject.value) forgetProjectLocally();
                  return;
                }
                isHydrating.value = true;
                try {
                  applyServerHeader(header);
                } finally {
                  await nextTick();
                  isHydrating.value = false;
                }
                // The new show's cart-only cues, as an open does: the old
                // show's would otherwise be what the next save sends.
                const { clearCartOnlyItems, addCartOnlyItem } = useCartItems();
                clearCartOnlyItems();
                for (const item of currentProject.value?.cartOnlyItems ?? []) addCartOnlyItem(item);
                void streamItemPages(server(), header.itemCount ?? 0);
              } catch (e) {
                console.warn('[useProject] project_changed refetch failed:', e);
              }
            })();
            break;
          }
        }
      } finally {
        // Defer the flag reset by a microtask so any reactive watchers
        // running this tick still see hydrating=true.
        queueMicrotask(() => { isHydrating.value = false; });
      }
    };

    server().onDocPatch(applyDocPatch);

    // Apply the server's connect/reconnect snapshot. Covers preview state;
    // transport + master gain + next-item are handled in useAudioEngine.
    server().onPlaybackSnapshot((snap: any) => {
      const prev = snap?.preview ?? {};
      previewItemUuid.value = prev.item_uuid || '';
      previewCueId.value = prev.cue_id || '';
    });

    // ---- Theme ----
    // Gone in U4. The colour scheme is the operator's, not the document's, so
    // there is nothing here to push at the project any more — usePreferences
    // owns it and writes it to their profile or this machine's store. What
    // remains of `theme` on a loaded document is legacy, read once by
    // adoptFromProject() below and dropped by the server on the next save.

    // ---- Settings ----
    const syncSettings = async () => {
      const next = toJSON((currentProject.value as any)?.settings);
      if (stableJson(next) === stableJson(lastSettings)) return;
      lastSettings = next;
      try { await server().patchSettings(next ?? {}); }
      catch (e) { console.warn('[useProject] patchSettings failed:', e); }
    };
    watch(() => (currentProject.value as any)?.settings, () => {
      if (isHydrating.value || !currentProject.value) return;
      if (settingsTimer) clearTimeout(settingsTimer);
      pendingSyncEpoch = projectEpoch.value;
      settingsTimer = setTimeout(() => { settingsTimer = null; void syncSettings(); }, 250);
    }, { deep: true });

    // ---- Cart slot bindings ----
    const syncCart = async () => {
      const next = toJSON(currentProject.value?.cartItems) ?? [];
      if (stableJson(next) === stableJson(lastCart)) return;
      // The pins as they are now: clearing a cart's old slot on the server
      // drops its pin there (and tells us), before it can be moved along.
      const pinsBefore = { ...(currentProject.value?.cartPinnedKeys ?? {}) };
      const prev = lastCart ?? [];
      lastCart = next;
      const cartByPrev = new Map<number, string>();
      const cartByCurr = new Map<number, string>();
      for (const c of prev)  if (typeof c?.slot === 'number') cartByPrev.set(c.slot, c.itemUuid ?? '');
      for (const c of next)  if (typeof c?.slot === 'number') cartByCurr.set(c.slot, c.itemUuid ?? '');
      for (const [slot] of cartByPrev) {
        if (!cartByCurr.has(slot)) { try { await server().clearCartSlot(slot); } catch {} }
      }
      for (const [slot, uuid] of cartByCurr) {
        if (cartByPrev.get(slot) !== uuid) { try { await server().setCartSlot(slot, uuid); } catch {} }
      }
      // A cart that moved takes its pinned key along; a cleared one drops it
      // (F-13). After the bindings, which the server checks pins against.
      useCartHotkeys().reconcilePinnedKeys(cartByPrev, cartByCurr, pinsBefore);
    };
    watch(() => currentProject.value?.cartItems, () => {
      if (isHydrating.value || !currentProject.value) return;
      if (cartTimer) clearTimeout(cartTimer);
      pendingSyncEpoch = projectEpoch.value;
      cartTimer = setTimeout(() => { cartTimer = null; void syncCart(); }, 250);
    }, { deep: true });

    // ---- Items + cart-only items (structural / per-item property changes) ----
    // The watcher only fires when the items array or cart-only items array
    // actually changes. We diff against `lastItems`/`lastCartOnly` to push
    // a minimal set of add/update/remove calls.
    //
    // CRUCIAL PERF NOTE: `{ deep: true }` makes Vue traverse the entire
    // items tree to maintain reactivity tracking. During streamItemPages
    // we push pages of 100 items each — re-running deep-tracking on each
    // push is O(n²) on the cumulative item count and is what makes the
    // UI hang for a few seconds on large projects. We solve that by NOT
    // installing the watcher up front: `installItemsWatcher` is called
    // from `refreshItemsBaselineAfterHydrate` (the hook fired after
    // streamItemPages finishes), and torn down in closeProject.
    const scheduleItemsDiff = () => {
      if (isHydrating.value || _suppressItemSyncCount.value > 0 || !currentProject.value) return;
      if (itemsTimer) clearTimeout(itemsTimer);
      pendingSyncEpoch = projectEpoch.value;
      itemsTimer = setTimeout(() => runItemsDiff().catch(e =>
        console.warn('[useProject] items diff failed:', e)
      ), 300);
    };

    const runItemsDiff = () => {
      if (itemsTimer) { clearTimeout(itemsTimer); itemsTimer = null; }
      let addsSent: () => void = () => {};
      const adds = new Promise<void>((resolve) => { addsSent = resolve; });
      itemAddsSent = Promise.allSettled([itemAddsSent, adds]);
      return syncItemsDiff(addsSent).finally(addsSent);
    };

    let stopItemsWatcher:    null | (() => void) = null;
    let stopCartOnlyWatcher: null | (() => void) = null;
    const installItemsWatcher = () => {
      if (stopItemsWatcher && stopCartOnlyWatcher) return;
      stopItemsWatcher    = watch(() => currentProject.value?.items,
                                  scheduleItemsDiff, { deep: true });
      stopCartOnlyWatcher = watch(() => currentProject.value?.cartOnlyItems,
                                  scheduleItemsDiff, { deep: true });
    };
    const uninstallItemsWatcher = () => {
      if (stopItemsWatcher)    { try { stopItemsWatcher(); }    catch {} stopItemsWatcher    = null; }
      if (stopCartOnlyWatcher) { try { stopCartOnlyWatcher(); } catch {} stopCartOnlyWatcher = null; }
    };
    _installItemsWatcherFn   = installItemsWatcher;
    _uninstallItemsWatcherFn = uninstallItemsWatcher;

    const flatten = (items: any[] | null | undefined,
                     cartOnly: any[] | null | undefined) => {
      const m = new Map<string, { item: any; parentUuid: string; cartOnly: boolean }>();
      const walk = (arr: any[] | null | undefined, parentUuid: string, isCartOnly: boolean) => {
        if (!Array.isArray(arr)) return;
        for (const it of arr) {
          if (!it || typeof it !== 'object') continue;
          const u = it.uuid;
          if (!u) continue;
          m.set(u, { item: it, parentUuid, cartOnly: isCartOnly });
          if (it.type === 'group' && Array.isArray(it.children)) walk(it.children, u, isCartOnly);
        }
      };
      walk(items, '', false);
      walk(cartOnly, '', true);
      return m;
    };

    async function syncItemsDiff(onAddsSent?: () => void) {
      const srv = server();
      if (!srv.connected) return;
      const p = currentProject.value;
      if (!p) return;
      const nextItems    = itemsToJSON(p.items)         ?? [];
      const nextCartOnly = itemsToJSON(p.cartOnlyItems) ?? [];

      const items_changed    = stableJson(nextItems)    !== stableJson(lastItems);
      const cartonly_changed = stableJson(nextCartOnly) !== stableJson(lastCartOnly);
      if (!items_changed && !cartonly_changed && batchOverrides.size === 0) return;

      const prev = flatten(lastItems, lastCartOnly);
      const curr = flatten(nextItems, nextCartOnly);
      // Edits a patch re-baselined mid-batch still go out (F-31).
      for (const [uuid, was] of batchOverrides) {
        const entry = prev.get(uuid);
        if (entry) entry.item = was;
      }
      batchOverrides.clear();

      // Rotate baselines BEFORE awaiting any API calls so a subsequent
      // watcher fire while we're mid-sync sees the new baseline.
      lastItems    = nextItems;
      lastCartOnly = nextCartOnly;

      // 1. Cross-parent moves: same uuid but its location changed — either a
      //    new parent group, or a transition between the playlist and the
      //    cart-only list. Must remove-then-add so the server re-files it in
      //    the right array/parent. (updateProjectItem only patches content.)
      for (const [uuid, { item, parentUuid, cartOnly }] of curr) {
        const before = prev.get(uuid);
        if (!before) continue;
        if (before.parentUuid === parentUuid && before.cartOnly === cartOnly) continue;
        try { await srv.removeProjectItem(uuid); } catch {}
        try { await srv.addProjectItem(item, parentUuid, cartOnly); } catch {}
      }

      // 2. Removes: items present in prev but gone from curr.
      for (const [uuid] of prev) {
        if (!curr.has(uuid)) { try { await srv.removeProjectItem(uuid); } catch {} }
      }

      // 3. Adds: items in curr that weren't in prev (and aren't cross-parent moves).
      for (const [uuid, { item, parentUuid, cartOnly }] of curr) {
        if (prev.has(uuid)) continue;
        try { await srv.addProjectItem(item, parentUuid, cartOnly); } catch {}
      }
      onAddsSent?.();

      // 4. Updates: items whose content changed (not cross-parent, not new).
      //
      // A group's own JSON embeds its full `children` array, so ANY child
      // property edit (e.g. a trim point) also changes the group's serialized
      // JSON — which would otherwise queue a *second*, redundant PATCH for the
      // group here, carrying a full snapshot of every child. The server's
      // update_item does a blind per-key merge (`it[k] = v`), so if that
      // group-level patch is built from a snapshot older than the child's own
      // more specific patch and lands after it (a real race under rapid edits
      // or concurrent activity — overlapping syncItemsDiff calls don't
      // serialize against each other), it silently reverts the child back to
      // the stale value embedded in the group's snapshot. Children are already
      // synced via their own uuid entries in this same loop — a group patch
      // should only ever carry the group's own metadata, never children.
      const withoutChildren = (it: any) =>
        it && it.type === 'group' ? { ...it, children: undefined } : it;
      // An item's `index` is its position, which every client and the server
      // work out for themselves (updateIndices after every structural patch;
      // the server walks the tree). A cue added to an early tab moves every
      // later index, and sending each of those as an item update took seconds
      // in a long show for nothing: the reorder below says it once.
      const withoutPosition = (it: any) => (it ? { ...it, index: undefined } : it);
      for (const [uuid, { item, parentUuid, cartOnly }] of curr) {
        const before = prev.get(uuid);
        if (!before) continue;
        if (before.parentUuid !== parentUuid || before.cartOnly !== cartOnly) continue; // handled in step 1
        const beforeCompare = withoutChildren(before.item);
        const nowCompare    = withoutChildren(item);
        if (stableJson(withoutPosition(beforeCompare)) === stableJson(withoutPosition(nowCompare))) continue;
        try { await srv.updateProjectItem(uuid, nowCompare); } catch {}
      }

      // 5. Reorder: for each parent level, if the item order changed call
      //    reorderProjectItems so other clients see the correct list order.
      //    The JavaScript Map preserves insertion order (= walk/array order),
      //    so [...map.entries()] gives items in their array position order.
      //    Cart-only items are addressed by slot, not list order, and the
      //    server reorder endpoint only touches the playlist — so exclude them
      //    here (they share parentUuid '' with playlist roots but must not be
      //    folded into the playlist's order).
      const parentUuidsInCurr = new Set<string>();
      for (const [, { parentUuid, cartOnly }] of curr) {
        if (!cartOnly) parentUuidsInCurr.add(parentUuid);
      }

      for (const parentUuid of parentUuidsInCurr) {
        const prevOrder = [...prev.entries()]
          .filter(([, v]) => !v.cartOnly && v.parentUuid === parentUuid)
          .map(([u]) => u);
        const currOrder = [...curr.entries()]
          .filter(([, v]) => !v.cartOnly && v.parentUuid === parentUuid)
          .map(([u]) => u);

        // Restrict comparison to items that exist in both snapshots so that
        // add/remove operations (already handled above) don't falsely look
        // like a reorder.
        const prevCommon = prevOrder.filter(u => curr.has(u));
        const currCommon = currOrder.filter(u => prev.has(u));
        // The server appends what was added. An item added anywhere else (onto
        // an earlier playlist tab, say) needs the order sent too, or the server
        // and every other client keep it at the end (F-10).
        const asServerHasIt = [...currCommon, ...currOrder.filter(u => !prev.has(u))];

        if (stableJson(prevCommon) !== stableJson(currCommon) ||
            stableJson(asServerHasIt) !== stableJson(currOrder)) {
          // Send the full current order for this parent (server ignores unknown uuids).
          try { await srv.reorderProjectItems(currOrder, parentUuid); } catch {}
        }
      }
    }
    _syncItemsDiffFn = runItemsDiff;

    // ---- Fallback for keys without granular endpoints ----
    // Only fires when one of the specific "no-endpoint-yet" fields changes
    // (cart slot bindings, project name). Critically does NOT fire on items
    // or settings — those have targeted watchers above.
    //
    // playbackKeys left this list in U4: the transport keymap is the person's
    // and goes to their profile. cartSlotKeys STAYS — a cart wall is the
    // show's layout, and the slot that fires the door slam has to be the same
    // slot for whoever is at the desk tonight.
    //
    // The cart keys have had their own route since F-03 (useCartHotkeys), so
    // only the name is left. The document it pushes leaves out every part
    // with its own route (tabs, pages, connections, cart keys): the server
    // keeps its copy of those, which may be newer than this client's.
    let fallbackTimer: ReturnType<typeof setTimeout> | null = null;
    watch([
      () => currentProject.value?.name,
    ], () => {
      if (isHydrating.value || !currentProject.value) return;
      if (fallbackTimer) clearTimeout(fallbackTimer);
      fallbackTimer = setTimeout(async () => {
        const p = currentProject.value;
        if (!p) return;
        // Only push the whole document for these rare fields. The cost is
        // acceptable here precisely because the trigger fires rarely.
        const doc: any = toJSON(p);
        for (const key of ['playlistTabs', 'cartPages', 'eventConnections', 'cartSlotKeys', 'cartPinnedKeys', 'remote', 'remoteLimits']) {
          delete doc[key];
        }
        try { await server().replaceProjectDocument(doc); }
        catch (e) { console.warn('[useProject] fallback PUT failed:', e); }
      }, 800);
    }, { deep: true });
  }

  const confirmRepair = () => { _repairPromiseResolve?.(true);  _repairPromiseResolve = null; };
  const cancelRepair  = () => { _repairPromiseResolve?.(false); _repairPromiseResolve = null; };

  // Guard a project-leaving action (New / Open / Close). Resolves true when
  // it's safe to proceed, false when the user cancels. When nothing is unsaved
  // it proceeds immediately. Otherwise it pops the unsaved-changes modal and
  // acts on the choice: "save" force-saves first (and aborts if that fails, so
  // the edits stay open), "discard" proceeds without saving, "cancel" aborts.
  const confirmUnsavedChanges = async (): Promise<boolean> => {
    // An autosave still waiting goes out first. If it can't be written, the
    // edit is unsaved after all.
    await flushPendingSave();
    if (!hasUnsavedChanges.value) return true;
    unsavedDialogVisible.value = true;
    return new Promise<boolean>((resolve) => {
      _unsavedPromiseResolve = async (choice) => {
        unsavedDialogVisible.value = false;
        _unsavedPromiseResolve = null;
        if (choice === 'cancel') { resolve(false); return; }
        resolve(choice === 'save' ? await saveProject({ force: true }) : true);
      };
    });
  };
  const unsavedSave    = () => _unsavedPromiseResolve?.('save');
  const unsavedDiscard = () => _unsavedPromiseResolve?.('discard');
  const unsavedCancel  = () => _unsavedPromiseResolve?.('cancel');

  // Drag-batch helpers — defined at composable scope so they're always
  // accessible from the return object regardless of the init-block latch.
  const beginItemBatch = () => { _suppressItemSyncCount.value++; };
  // Bug fix: this used to call only _captureBaselinesFn(), which re-snapshots
  // the *current* (just-dragged, never-sent) item state as the new baseline —
  // marking the drag's final value as "already in sync" without ever pushing
  // it to the server. The change looked fine locally but the server (and the
  // saved project file) kept the pre-drag value, so it silently reverted on
  // the next reload. _syncItemsDiffFn() (syncItemsDiff) is what actually
  // diffs against the old baseline and pushes the change before rotating it —
  // call that first, then _captureBaselinesFn() as a safety net for the
  // non-item fields (cart/theme/settings) it also baselines.
  const endItemBatch = () => {
    _suppressItemSyncCount.value = 0;
    _syncItemsDiffFn().catch(e => console.warn('[useProject] endItemBatch sync failed:', e));
    _captureBaselinesFn();
  };

  return {
    currentProject,
    selectedItem,
    selectedItems,
    propertiesPanelOpen,
    activeCues,
    waveformUpdateKey,
    triggerWaveformUpdate,
    toggleItemSelection,
    openItemProperties,
    selectAllItems,
    duplicateItems,
    copyItemsToClipboard,
    pasteItemsFromClipboard,
    getSelectedItems,
    getAllItemsFlat,
    resolveProjectPath,
    createNewProject,
    openProject,
    openServerUnreachable,
    tryRejoinExistingProject,
    resumeProjectOnServer,
    applyServerItemPatch,
    saveProject,
    flushPendingSave,
    hasUnsavedChanges,
    autoSaveEnabled,
    indexDisplayStart,
    formatItemIndex,
    parseItemIndexInput,
    setAutoSave,
    closeProject,
    addItem,
    markPendingAutoProcess,
    consumePendingAutoProcess,
    removeItem,
    findItemByUuid,
    findItemByIndex,
    moveItem,
    updateIndices,
    projectFilePath: projectFilePathRef,
    projectEpoch,
    isLoading,
    loadingMessage,
    audioLoadingProgress,
    previewItemUuid,
    advancePending,
    previewCueId,
    startPreview,
    stopPreview,
    repairDialogVisible,
    repairDialogIssues,
    confirmRepair,
    cancelRepair,
    unsavedDialogVisible,
    confirmUnsavedChanges,
    unsavedSave,
    unsavedDiscard,
    unsavedCancel,
    selectionContext,
    deleteSelection,
    deleteCartItems,
    requestDeleteFromButton,
    requestDeleteFromKeyboard,
    deleteDialogVisible,
    deleteDialogCount,
    deleteDialogName,
    deleteDialogAllowOnly,
    deleteDialogConfirmAll,
    deleteDialogConfirmOnly,
    deleteDialogCancel,
    beginItemBatch,
    endItemBatch,
  };
};
