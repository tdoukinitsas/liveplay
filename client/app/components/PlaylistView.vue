<template>
  <div class="playlist-view">
    <div class="playlist-header">
      <div class="playlist-title">
        <h2>{{ t('playlist.title') }}</h2>
        <TabStrip v-if="playlistTabs.length <= 1" kind="playlist" />
      </div>
      <div class="playlist-header-right">
        <!-- Import / add-group are edit actions — hidden in Show Mode. Titles
             carry the names once a narrow pane has dropped the labels. -->
        <div v-if="!showMode" class="playlist-actions">
          <Btn icon="audio_file" :text="t('playlist.importAudio')" :title="t('playlist.importAudio')" :disabled="!currentProject" @click="handleImport" />
          <Btn v-if="!inBrowser" icon="youtube_activity" :text="t('youtube.importFromYouTube')" :title="server.isLocalServer ? t('youtube.importFromYouTube') : t('youtube.localOnly')" bg-style="youtube" :disabled="!currentProject || !server.isLocalServer" @click="showYouTubeModal = true" />
          <Btn icon="folder" :text="t('playlist.addGroup')" :title="t('playlist.addGroup')" :disabled="!currentProject" @click="handleAddGroup" />
        </div>
        <PaneControls v-if="!isDetachedWindow" pane="playlist" :divided="!showMode" />
      </div>
    </div>
    <TabStrip v-if="playlistTabs.length > 1" kind="playlist" />

    
    <!-- Issue #80: media files the server can't find. Shown in Show Mode
         too (an operator should know before the cue is fired); relinking is
         an edit action, so the button is not. -->
    <div v-if="missingCount > 0" class="missing-media-banner">
      <span class="material-symbols-rounded">link_off</span>
      <span class="missing-media-text">
        {{ locateResult || t('missingMedia.banner', { count: missingCount }) }}
      </span>
      <Btn v-if="!showMode" icon="folder_open" :text="t('missingMedia.locate')"
           :title="t('missingMedia.locateHint')" :disabled="locating"
           @click="locatePickerOpen = true" />
    </div>

    <div
      ref="scrollContainer"
      class="playlist-content"
      @drop="handleDrop"
      @dragover.prevent
      @pointerenter="pointerOverPlaylist = true"
      @pointerleave="pointerOverPlaylist = false"
      @wheel="handlePlaylistZoomWheel"
    >
      <div v-if="itemsOnActiveTab.length === 0" class="empty-state">
        <p>{{ t('playlist.noItems') }}</p>
        <p class="hint">{{ t('playlist.importHint') }}</p>
      </div>
      
      <div v-else class="item-list" :style="{ '--playlist-item-scale': playlistZoom }">
        <PlaylistItem
          v-for="item in visibleItems"
          :key="item.uuid"
          :item="item"
          :depth="0"
        />
        <!-- Placeholder row so the user sees mounting is in progress while
             the remaining items hydrate across the next few frames. -->
        <div v-if="visibleItems.length < itemsOnActiveTab.length"
             class="item-list-progress">
          {{ t('common.loading') }} ({{ visibleItems.length }} / {{ itemsOnActiveTab.length }})
        </div>
      </div>
    </div>

    <!-- YouTube Import Modal -->
    <YouTubeImportModal :isOpen="showYouTubeModal" @close="showYouTubeModal = false" />

    <!-- "Locate missing media…": a folder on the SERVER, so it works for a
         remote server as well as a local one. -->
    <ServerFilePickerModal :open="locatePickerOpen"
                           mode="directory"
                           filter="audio"
                           :start-path="currentProject?.folderPath || ''"
                           @pick="onLocatePick"
                           @close="locatePickerOpen = false" />

    <!-- Audio Import Modal — server browse + native upload -->
    <AudioImportModal :open="showImportModal"
                      @pick="onImportPick"
                      @close="showImportModal = false" />
  </div>
</template>

<script setup lang="ts">
import { v4 as uuidv4 } from 'uuid';
import { ref } from 'vue';
import YouTubeImportModal from './YouTubeImportModal.vue';
import AudioImportModal from './AudioImportModal.vue';
import Btn from './Btn.vue';
import PaneControls from './PaneControls.vue';
import TabStrip from './TabStrip.vue';
import { triggerRef } from 'vue';
import type { AudioItem, GroupItem } from '~/types/project';
import { DEFAULT_AUDIO_ITEM, DEFAULT_GROUP_ITEM, transitionDefaultsForImport, anchorStartNextMarker } from '~/types/project';
import { applyAutoProcessing, buildWaveformFromChannels, parseWaveformFileData } from '~/utils/audio';
import { useOutputTarget } from '~/composables/useOutputTarget';
import { IN_BROWSER } from '~/composables/useLiveplayServer';

const props = defineProps<{ isDetachedWindow?: boolean }>();
const { playlistTabs, itemsOnActiveTab, activePlaylistTabId, selectTab, followLabel } = useShowTabs();
const { mount: mountWindowHotkeys, unmount: unmountWindowHotkeys } = useCartHotkeys();
const server = useLiveplayServer();
const { currentProject, addItem, consumePendingAutoProcess, updateIndices, saveProject, triggerWaveformUpdate, isLoading, getAllItemsFlat, resolveProjectPath, findItemByUuid, projectEpoch } = useProject();
const { t } = useLocalization();
const { levels: outputTargetLevels } = useOutputTarget();
const { activeCues, nextItemOverrideUuid } = useAudioEngine();
const { uiMode } = useUiMode();
const { revealSelection, commitReveal, clearReveals } = usePlaylistReveal();
// Same useState key useProject/useShowControl bind to — watching the uuid (not
// the `selectedItem` computed) means we react to the selection MOVING, not to
// the item object being rebuilt by a server-pushed document.
const selectedItemUuid = useState<string | null>('selectedItemUuid', () => null);
const showMode = computed(() => uiMode.value === 'playback');
const scrollContainer = ref<HTMLElement | null>(null);
const PLAYLIST_ZOOM_KEY = 'liveplay.playlistZoom';
const DEFAULT_PLAYLIST_ZOOM = 1;
const MIN_PLAYLIST_ZOOM = 0.6;
const MAX_PLAYLIST_ZOOM = 1.4;
const PLAYLIST_ZOOM_STEP = 0.05;
const ZOOM_WHEEL_DELTA = 80;
const playlistZoom = ref(DEFAULT_PLAYLIST_ZOOM);
const pointerOverPlaylist = ref(false);
let wheelZoomDelta = 0;

const clampPlaylistZoom = (value: number): number =>
  Number.isFinite(value)
    ? Number(Math.min(MAX_PLAYLIST_ZOOM, Math.max(MIN_PLAYLIST_ZOOM, value)).toFixed(2))
    : DEFAULT_PLAYLIST_ZOOM;

const setPlaylistZoom = (value: number) => {
  playlistZoom.value = clampPlaylistZoom(
    Math.round(value / PLAYLIST_ZOOM_STEP) * PLAYLIST_ZOOM_STEP,
  );
  try { localStorage.setItem(PLAYLIST_ZOOM_KEY, String(playlistZoom.value)); } catch { /* ignore */ }
};

const handlePlaylistZoomWheel = (event: WheelEvent) => {
  if (!event.ctrlKey && !event.metaKey) return;
  event.preventDefault();
  wheelZoomDelta += event.deltaY;
  const steps = Math.trunc(wheelZoomDelta / ZOOM_WHEEL_DELTA);
  if (steps === 0) return;
  wheelZoomDelta -= steps * ZOOM_WHEEL_DELTA;
  setPlaylistZoom(playlistZoom.value - steps * PLAYLIST_ZOOM_STEP);
};

const handlePlaylistZoomKeydown = (event: KeyboardEvent) => {
  if (!pointerOverPlaylist.value || (!event.ctrlKey && !event.metaKey)) return;
  if (document.activeElement?.matches('input, textarea, select, [contenteditable]')) return;

  if (event.key === '0' || event.code === 'Numpad0') {
    setPlaylistZoom(DEFAULT_PLAYLIST_ZOOM);
  } else if (['+', '='].includes(event.key) || event.code === 'NumpadAdd') {
    setPlaylistZoom(playlistZoom.value + PLAYLIST_ZOOM_STEP);
  } else if (['-', '_'].includes(event.key) || event.code === 'NumpadSubtract') {
    setPlaylistZoom(playlistZoom.value - PLAYLIST_ZOOM_STEP);
  } else {
    return;
  }

  event.preventDefault();
};

const handlePlaylistZoomStorage = (event: StorageEvent) => {
  if (event.key !== PLAYLIST_ZOOM_KEY) return;
  playlistZoom.value = event.newValue === null
    ? DEFAULT_PLAYLIST_ZOOM
    : clampPlaylistZoom(Number(event.newValue));
};

onMounted(() => {
  try {
    const stored = localStorage.getItem(PLAYLIST_ZOOM_KEY);
    if (stored !== null) playlistZoom.value = clampPlaylistZoom(Number(stored));
  } catch { /* ignore */ }
  window.addEventListener('keydown', handlePlaylistZoomKeydown, true);
  window.addEventListener('storage', handlePlaylistZoomStorage);
  // A pop-out has no workspace to own the transport keys.
  if (props.isDetachedWindow) mountWindowHotkeys();
});

// Auto-process only items that were just imported this session (marked by
// addItem). Consumes the mark so it never runs twice for the same item.
function maybeAutoProcess(item: AudioItem) {
  if (!consumePendingAutoProcess(item.uuid)) return;
  const settings = (currentProject.value as any)?.settings;
  if (!settings?.disableAutoVolumeAndTrim) {
    applyAutoProcessing(item, outputTargetLevels.value.autoVolumeTargetDb);
  }
  // The default start-next marker was placed relative to the import-time
  // duration; re-anchor it to the final (possibly auto-trimmed) out point.
  anchorStartNextMarker(item);
}

const showYouTubeModal = ref(false);
// YouTube import runs in the desktop app's main process; a phone has none.
const inBrowser = IN_BROWSER;
const showImportModal  = ref(false);

// ---- Missing media (issue #80) ----
const { missingCount, locate } = useMissingMedia();
const locatePickerOpen = ref(false);
const locating = ref(false);
const locateResult = ref('');
let locateResultTimer: ReturnType<typeof setTimeout> | null = null;
const onLocatePick = async (folder: string) => {
  locatePickerOpen.value = false;
  if (!folder) return;
  locating.value = true;
  try {
    const r = await locate(folder);
    locateResult.value = t('missingMedia.locateResult',
      { relinked: r.relinked.length, missing: r.missing.length });
  } catch (e: any) {
    locateResult.value = t('missingMedia.locateFailed', { error: e?.message ?? String(e) });
  } finally {
    locating.value = false;
    if (locateResultTimer) clearTimeout(locateResultTimer);
    locateResultTimer = setTimeout(() => { locateResult.value = ''; }, 8000);
  }
};

// ---------------------------------------------------------------------------
// Progressive mount.
// ---------------------------------------------------------------------------
// <PlaylistItem> is a heavy component (~1000 LOC, observers, refs). Mounting
// hundreds of them in a single tick freezes the renderer for hundreds of ms
// after the project header arrives. We mount in chunks across animation
// frames so the workspace stays interactive while the rest hydrate.
//
// First batch is sized to fill a typical viewport (~25 rows). Subsequent
// batches are larger (50/RAF) since by then the user is already looking at
// rendered content — they tolerate background work better than initial blank.
const INITIAL_RENDER  = 25;
const RENDER_INCREMENT = 50;
const renderLimit = ref(INITIAL_RENDER);

const visibleItems = computed(() => {
  const all = itemsOnActiveTab.value;
  return renderLimit.value >= all.length ? all : all.slice(0, renderLimit.value);
});

// Whenever the project changes (open/new/close), reset the mount window and
// kick off the progressive expansion.
let raf: number | null = null;
function scheduleMoreItems() {
  if (raf !== null) return;
  raf = requestAnimationFrame(() => {
    raf = null;
    const total = itemsOnActiveTab.value.length;
    if (renderLimit.value >= total) return;
    renderLimit.value = Math.min(total, renderLimit.value + RENDER_INCREMENT);
    if (renderLimit.value < total) scheduleMoreItems();
  });
}

// React to (a) new project loaded, (b) streamed pages appended, (c) user adds.
watch(
  () => itemsOnActiveTab.value.length,
  (total) => {
    if (total === 0) { renderLimit.value = INITIAL_RENDER; return; }
    if (renderLimit.value < total) scheduleMoreItems();
  },
  { immediate: true },
);

// ---------------------------------------------------------------------------
// "UI scrolls to currently playing" (a preference of the person reading the
// list, default off — it moved off the project in U4).
// Keep the currently-playing row centred so long lists follow playback. The
// server owns playback; this only mirrors it — we watch which item is playing
// and, when enabled, scroll its row into the middle of the list container.
// ---------------------------------------------------------------------------
const { scrollToPlaying: scrollToPlayingEnabled } = usePreferences();
// Follow the most-recently-started active cue (during a seamless advance the
// incoming cue is the newer entry, which is the one worth centring on).
const primaryPlayingUuid = computed<string | null>(() => {
  const keys = [...activeCues.value.keys()];
  return keys.length ? keys[keys.length - 1]! : null;
});

function scrollItemIntoView(uuid: string, block: ScrollLogicalPosition = 'center') {
  const container = scrollContainer.value;
  if (!container) return;
  const el = container.querySelector<HTMLElement>(`[data-item-uuid="${uuid}"]`);
  if (el) {
    el.scrollIntoView({ block, behavior: 'smooth' });
    return;
  }
  // Row not mounted yet (progressive mount window / nested group): bump the
  // render window to include the item's top-level ancestor, then retry.
  const item = findItemByUuid(uuid);
  const topIndex = item?.index?.[0];
  if (typeof topIndex !== 'number') return;
  const root = currentProject.value?.items[topIndex];
  const position = root ? itemsOnActiveTab.value.indexOf(root) : -1;
  if (position >= renderLimit.value) {
    renderLimit.value = position + 1;
    nextTick(() => scrollItemIntoView(uuid, block));
  }
}

// "Follow the playing item" reaches across tabs. Nothing else moves this
// window's tab on its own: selection is shared between operators, and one of
// them clicking a cue must not change what another is looking at. Nor in a
// popped-out tab, which is that tab's window: it follows inside its own tab
// and never turns into whichever tab is playing.
function showTabOfItem(uuid: string) {
  if (props.isDetachedWindow) return;
  const topIndex = findItemByUuid(uuid)?.index?.[0];
  if (typeof topIndex !== 'number' || topIndex < 0) return;
  const root = currentProject.value?.items[topIndex];
  if (!root) return;
  const tabs = playlistTabs.value;
  const tabId = root.tabId && tabs.some(tab => tab.id === root.tabId) ? root.tabId : tabs[0]?.id;
  if (tabId && tabId !== activePlaylistTabId.value) selectTab('playlist', tabId);
}

watch(
  [primaryPlayingUuid, scrollToPlayingEnabled],
  ([uuid, enabled]) => {
    if (!enabled || !uuid) return;
    if (!followLabel.value) showTabOfItem(uuid);
    nextTick(() => scrollItemIntoView(uuid));
  },
);

// ---------------------------------------------------------------------------
// Keep the selection reachable.
// ---------------------------------------------------------------------------
// The selection can be moved from off-screen — the select-up/select-down key
// bindings, MIDI, or a Companion surface via the server. This window's keys
// and MIDI step within the playlist tab it is showing (selectStepInView), but
// the next cue can still be scrolled away or inside a collapsed group, and a
// step from elsewhere can land anywhere. Hold the group open (see
// usePlaylistReveal), then scroll.
//
// `block: 'nearest'` rather than 'center': it is a no-op when the row is
// already fully visible, so ordinary mouse clicks never jerk the list around,
// and an off-screen selection is brought in with the smallest move that works.
watch(selectedItemUuid, (uuid) => {
  revealSelection(uuid);
  if (!uuid) return;
  // A revealed group renders its children on the next flush, so the row we
  // want to scroll to does not exist yet at this point.
  nextTick(() => scrollItemIntoView(uuid, 'nearest'));
});

// Playing a cue or arming one as Up Next is a commitment: the group it lives
// in stops being a temporary peek and becomes normally expanded, staying open
// until the operator collapses it by hand. nextItemOverrideUuid covers both an
// operator arming and the server's own arming after a cue ends.
// Keyed on the joined uuids, not the array: activeCues is rewritten on every
// playhead tick, and an array getter would re-fire the tree walk ~20x/sec.
watch(
  () => [...activeCues.value.keys()].join('|'),
  (keys) => { for (const uuid of keys.split('|')) if (uuid) commitReveal(uuid); },
);
watch(nextItemOverrideUuid, (uuid) => {
  if (uuid) commitReveal(uuid);
});

onUnmounted(() => {
  if (raf !== null) { cancelAnimationFrame(raf); raf = null; }
  window.removeEventListener('keydown', handlePlaylistZoomKeydown, true);
  window.removeEventListener('storage', handlePlaylistZoomStorage);
  if (props.isDetachedWindow) unmountWindowHotkeys();
});

// Another tab starts at the top of its list.
watch(activePlaylistTabId, () => {
  renderLimit.value = INITIAL_RENDER;
  if (itemsOnActiveTab.value.length > renderLimit.value) scheduleMoreItems();
  nextTick(() => { if (scrollContainer.value) scrollContainer.value.scrollTop = 0; });
});

// Queue waveform generation for every audio item that lacks peaks.
// We can't gate on isLoading flipping false — it flips before
// streamItemPages() has pushed any pages, so the items array is still
// empty at that moment. Instead we react to items actually appearing
// (length change), debounced so each streamed page doesn't fire its
// own request storm, and track which uuids we've already requested
// so we don't re-queue on every change.
const requestedWaveformUuids = new Set<string>();
let waveformScanTimer: ReturnType<typeof setTimeout> | null = null;
const scanForMissingWaveforms = async () => {
  if (!currentProject.value) return;
  try {
    const server = (await import('~/composables/useLiveplayServer')).useLiveplayServer();
    const folder = currentProject.value.folderPath || '';
    // Include cart-only items too — they live in a separate array and the
    // playlist flatten wouldn't otherwise reach them, so cart slots backed
    // by cart-only audio would never get their waveforms generated.
    const cartOnly = (currentProject.value.cartOnlyItems ?? []) as AudioItem[];
    const all = [...getAllItemsFlat(), ...cartOnly];
    for (const item of all) {
      if (item.type !== 'audio') continue;
      const ai = item as AudioItem;
      if (ai.waveform) continue;
      if (requestedWaveformUuids.has(ai.uuid)) continue;

      // Prefer the explicit server-absolute path written by the new import
      // flow. Fall back to project-folder + relative mediaPath for items
      // saved before mediaServerPath was introduced, so legacy projects
      // still get waveforms after a reopen.
      let path = ai.mediaServerPath || '';
      if (!path && ai.mediaPath && folder) {
        const rel = ai.mediaPath.replace(/^[\\/]+/, '');
        path = `${folder.replace(/[\\/]+$/, '')}/${rel}`;
      }
      if (!path) continue;

      requestedWaveformUuids.add(ai.uuid);
      server.requestWaveformGeneration(path, ai.uuid).catch(() => {
        requestedWaveformUuids.delete(ai.uuid);
      });
    }
  } catch (e) {
    console.warn('[waveform] project-load waveform generation failed:', e);
  }
};
watch(
  () => [
    currentProject.value?.folderPath ?? '',
    currentProject.value?.name ?? '',
    currentProject.value?.items?.length ?? 0,
    projectEpoch.value,
  ],
  ([folder, name, , epoch], [prevFolder, prevName, , prevEpoch] = ['', '', 0, 0]) => {
    // Reset the "already requested" tracker when the project changes. Temporary
    // group reveals go with it — they point at uuids from the old document.
    //
    // The epoch check covers reloads of the SAME project, where folderPath and
    // name are both unchanged: session recovery re-hydrates from the server
    // with fresh items that carry no peaks, and without a reset every uuid
    // would still be marked "already requested" from before the disconnect, so
    // nothing would ever ask the server for them again.
    if (folder !== prevFolder || name !== prevName || epoch !== prevEpoch) {
      requestedWaveformUuids.clear();
      clearReveals();
    }
    if (waveformScanTimer) clearTimeout(waveformScanTimer);
    waveformScanTimer = setTimeout(scanForMissingWaveforms, 150);
  },
);
// Also watch cartOnlyItems separately — the scanner needs to re-run when
// new cart items appear (cart hydration happens after the playlist).
watch(
  () => currentProject.value?.cartOnlyItems?.length ?? 0,
  () => {
    if (waveformScanTimer) clearTimeout(waveformScanTimer);
    waveformScanTimer = setTimeout(scanForMissingWaveforms, 150);
  },
  { immediate: true },
);

const handleImport = () => {
  if (!currentProject.value) return;
  showImportModal.value = true;
};

// Called once per file the user selected in the modal (server browse or upload).
// The path is always a server-side absolute path at this point.
const onImportPick = async (serverPaths: string | string[]) => {
  // The modal now batches selections; accept either a single path (legacy) or
  // an array. Import sequentially so each item gets a stable, ordered index.
  const paths = Array.isArray(serverPaths) ? serverPaths : [serverPaths];
  for (const p of paths) {
    await importFromServerPath(p);
  }
  showImportModal.value = false;
};

// Import a file that is already on (or accessible from) the server.
// 1. Copy the source into the project's media root so the project owns the file.
// 2. Fetch duration metadata.
// 3. Add the AudioItem immediately (no waveform yet).
// 4. Queue async waveform generation — result arrives via 'waveform_ready' WS.
const importFromServerPath = async (serverPath: string) => {
  if (!currentProject.value) return;
  try {
    const server = (await import('~/composables/useLiveplayServer')).useLiveplayServer();

    // Copy file to the project's media root (no-op if already there).
    let destPath = serverPath;
    try {
      destPath = await server.copyToMedia(serverPath);
    } catch (e) {
      console.warn('[import] copyToMedia failed, using original path:', e);
    }

    const fileName = destPath.split(/[\\/]/).pop() || 'audio';
    const uuid = uuidv4();

    // Best-effort metadata — gives duration without a full decode on the client.
    let duration = 0;
    try {
      const md: any = await server.fetchMetadata(destPath);
      if (md && typeof md.duration_ms === 'number') duration = md.duration_ms / 1000;
    } catch (e) {
      console.warn('[import] fetchMetadata failed, falling back to 0 duration:', e);
    }

    const audioItem: AudioItem = {
      ...DEFAULT_AUDIO_ITEM,
      ...transitionDefaultsForImport((currentProject.value as any)?.settings?.defaultTransitionMode, duration),
      uuid,
      index: [currentProject.value.items.length],
      displayName: fileName.replace(/\.[^/.]+$/, ''),
      type: 'audio',
      mediaFileName: fileName,
      mediaPath: `media/${fileName}`,
      mediaServerPath: destPath,
      // Stored relative to the project folder so the project stays portable.
      waveformPath: `waveforms/${uuid}.json`,
      waveform: undefined,
      outPoint: duration,
      duration,
    } as AudioItem;

    addItem(audioItem);

    // Persist the import right away: when autosave is on this writes the file
    // AND ships the full document (mirroring the new cue into the engine); when
    // autosave is off it flags unsaved changes while the items diff-watcher
    // still syncs the cue live. Either way the engine gets a cue immediately so
    // the item is playable without waiting for a later manual save.
    await saveProject();

    // Queue waveform generation — server responds via 'waveform_ready' doc_patch.
    server.requestWaveformGeneration(destPath, uuid).catch(e => {
      console.warn(`[waveform] generation request failed for ${audioItem.displayName}:`, e);
    });
  } catch (e) {
    console.error('Error importing from server path:', e);
  }
};

const importAudioFile = async (sourcePath: string) => {
  if (!currentProject.value) return;

  try {
    const fileName = sourcePath.split(/[\\/]/).pop() || 'audio.mp3';
    const uuid = uuidv4();
    const destPath = `${currentProject.value.folderPath}/media/${fileName}`;
    
    // Copy file to media folder
    const copyResult = await window.electronAPI.copyFile(sourcePath, destPath);
    if (!copyResult.success) {
      console.error('Failed to copy file:', copyResult.error);
      return;
    }

    // Get audio duration
    const duration = await getAudioDuration(destPath);

    // Create audio item WITHOUT waveform (will be generated async via ffmpeg)
    const audioItem: AudioItem = {
      ...DEFAULT_AUDIO_ITEM,
      ...transitionDefaultsForImport((currentProject.value as any)?.settings?.defaultTransitionMode, duration),
      uuid,
      index: [currentProject.value.items.length],
      displayName: fileName.replace(/\.[^/.]+$/, ''), // Remove extension
      type: 'audio',
      mediaFileName: fileName,
      mediaPath: `media/${fileName}`, // Store relative path to project folder
      waveformPath: `waveforms/${uuid}.json`, // Relative — keeps the project portable
      waveform: undefined, // Will be generated asynchronously
      outPoint: duration,
      duration
    } as AudioItem;

    // Add item immediately (no blocking)
    addItem(audioItem);
    
    // Generate waveform asynchronously using ffmpeg
    generateWaveformAsync(audioItem);
  } catch (error) {
    console.error('Error importing audio:', error);
  }
};

const generateWaveformAsync = async (item: AudioItem) => {
  try {
    if (!currentProject.value) return;

    // Non-Electron / server mode: skip the file-system checks and go straight
    // to the server waveform endpoint.
    if (!window.electronAPI) {
      if (item.mediaServerPath) {
        try {
          const server = (await import('~/composables/useLiveplayServer')).useLiveplayServer();
          const serverWf = await server.fetchWaveformByPath(item.mediaServerPath);
          const duration = serverWf.duration_ms / 1000;
          // All source channels, not just the left one (#47).
          const built = buildWaveformFromChannels(serverWf.channels, duration);
          const peaks = built?.peaks ?? [];
          if (built && peaks.length > 0) {
            item.waveform = built;
            if (duration > 0) { item.duration = duration; item.outPoint = duration; }
            maybeAutoProcess(item);
            triggerWaveformUpdate();
            console.log(`[waveform] server: ${item.displayName} — ${peaks.length} buckets, ${duration.toFixed(2)}s`);
          }
        } catch (e) {
          console.warn(`[waveform] server fetch failed for ${item.displayName}:`, e);
        }
      }
      return;
    }

    // Electron path: check for a cached waveform file first.
    // Ensure waveforms directory exists
    const waveformsDir = `${currentProject.value.folderPath}/waveforms`;
    await window.electronAPI.ensureDirectory(waveformsDir);

    // Check if waveform file already exists and is valid
    const existingWaveform = await window.electronAPI.readFile(resolveProjectPath(item.waveformPath));
    if (existingWaveform.success && existingWaveform.data) {
      try {
        // Accepts both the server's per-channel cache and legacy ffmpeg files.
        const waveformData = parseWaveformFileData(JSON.parse(existingWaveform.data));

        if (waveformData) {
          item.waveform = waveformData;

          // Update duration from waveform data if available (more accurate than Audio API)
          if (waveformData.duration && waveformData.duration > 0) {
            item.duration = waveformData.duration;
            item.outPoint = waveformData.duration;
          }

          maybeAutoProcess(item);
          triggerWaveformUpdate();
          console.log(`Existing waveform loaded for ${item.displayName}`);
          return;
        }
        console.warn('Invalid waveform format, regenerating...');
      } catch (e) {
        console.warn('Failed to parse existing waveform, regenerating...');
      }
    }

    // Check if generateWaveform is available (Electron path)
    if (!window.electronAPI?.generateWaveform) {
      // Server fallback: use /api/waveform_path if this item has a server path.
      // The fetch is async so the UI is never blocked; the waveform appears when ready.
      if (item.mediaServerPath) {
        try {
          const server = (await import('~/composables/useLiveplayServer')).useLiveplayServer();
          const serverWf = await server.fetchWaveformByPath(item.mediaServerPath);
          // Keep every channel; `peaks` is their per-bucket max (#47).
          const duration = serverWf.duration_ms / 1000;
          const built = buildWaveformFromChannels(serverWf.channels, duration);
          const peaks = built?.peaks ?? [];
          if (built && peaks.length > 0) {
            item.waveform = built;
            if (duration > 0) {
              item.duration = duration;
              item.outPoint = duration;
            }
            maybeAutoProcess(item);
            triggerWaveformUpdate();
            console.log(`[waveform] server: ${item.displayName} — ${peaks.length} buckets, ${duration.toFixed(2)}s`);
          }
        } catch (e) {
          console.warn(`[waveform] server fetch failed for ${item.displayName}:`, e);
        }
      } else {
        console.warn('[waveform] no Electron API and no mediaServerPath — skipping waveform generation');
      }
      return;
    }

    // Generate waveform using ffmpeg (non-blocking)
    const mediaPath = `${currentProject.value.folderPath}/media/${item.mediaFileName}`;
    const result = await window.electronAPI.generateWaveform(mediaPath, resolveProjectPath(item.waveformPath));

    if (result.success) {
      console.log(`Started waveform generation for ${item.displayName}`);

      // Start polling for waveform file (check every 2 seconds)
      const pollInterval = setInterval(async () => {
        try {
          const waveformFile = await window.electronAPI.readFile(resolveProjectPath(item.waveformPath));
          if (waveformFile.success && waveformFile.data) {
            const waveformData = parseWaveformFileData(JSON.parse(waveformFile.data));

            if (waveformData) {
              item.waveform = waveformData;

              // Update duration from waveform data if available (more accurate than Audio API)
              if (waveformData.duration && waveformData.duration > 0) {
                item.duration = waveformData.duration;
                item.outPoint = waveformData.duration;
              }

              maybeAutoProcess(item);
              // Force Vue reactivity update
              triggerWaveformUpdate();

              // Stop polling once loaded
              clearInterval(pollInterval);
              console.log(`Waveform loaded for ${item.displayName} (${waveformData.peaks.length} peaks, ${waveformData.duration?.toFixed(2)}s)`);
            }
          }
        } catch (error) {
          console.error('Error polling for waveform:', error);
        }
      }, 2000);

      // Stop polling after 30 seconds to prevent infinite polling
      setTimeout(() => {
        clearInterval(pollInterval);
      }, 30000);
    } else {
      console.error('Failed to generate waveform:', result.error);
    }
  } catch (error) {
    console.error('Error generating waveform:', error);
  }
};

const getAudioDuration = async (filePath: string): Promise<number> => {
  // Simplified - would use proper audio decoding
  return new Promise((resolve) => {
    if (import.meta.client) {
      const audio = new Audio(`file://${filePath}`);
      audio.addEventListener('loadedmetadata', () => {
        resolve(audio.duration);
      });
      audio.addEventListener('error', () => {
        resolve(60); // Default fallback
      });
    } else {
      resolve(60);
    }
  });
};

const handleAddGroup = () => {
  if (!currentProject.value) return;

  const groupItem: GroupItem = {
    ...DEFAULT_GROUP_ITEM,
    uuid: uuidv4(),
    index: [currentProject.value.items.length],
    displayName: t('playlist.newGroup'),
    type: 'group',
    children: [] // Create a new array for each group to avoid shared references
  } as GroupItem;

  addItem(groupItem);
  saveProject();
};

const handleDrop = async (e: DragEvent) => {
  e.preventDefault();

  // Playlist is read-only in Show Mode — ignore drops (incl. OS file drops).
  if (showMode.value) return;
  if (!e.dataTransfer) return;

  // Cart slot dropped onto empty playlist space → promote it to a standalone
  // playlist item (fresh uuid) appended at the end, and free the cart slot.
  // (Drops landing on an existing row are handled by PlaylistItem.)
  if (e.dataTransfer.getData('cart-slot') && currentProject.value) {
    const cartUuid = e.dataTransfer.getData('item-uuid');
    const { findItemByUuid, deleteCartItems } = useProject();
    const cartSrc = findItemByUuid(cartUuid);
    if (!cartSrc || cartSrc.type !== 'audio') return;
    const clone: AudioItem = {
      ...(cartSrc as AudioItem),
      uuid: uuidv4(),
      index: [currentProject.value.items.length],
    } as AudioItem;
    addItem(clone);
    deleteCartItems([cartUuid]);   // saves
    return;
  }

  const audioFiles = useImportNotice().keepPlayable(Array.from(e.dataTransfer.files), file => file.name);
  if (audioFiles.length === 0) return;

  // Files dropped from the OS must be uploaded to (or copied into) the
  // server's media root and registered with the project — the server owns
  // playback and addresses media by its own paths. The old local-copy path
  // (importAudioFile) left the item with no server-resolvable media, so the
  // engine could never create a cue for it ("PLAY: ?" in the server log).
  const server = (await import('~/composables/useLiveplayServer')).useLiveplayServer();
  for (const file of audioFiles) {
    const serverPath = await server.resolveDroppedFileToMedia(file);
    if (serverPath) await importFromServerPath(serverPath);
  }
};
</script>

<style scoped>
.playlist-view {
  width: 100%;
  height: 100%;
  display: flex;
  flex-direction: column;
  background-color: var(--color-background);
  /* Named container for the header's label-collapsing query. */
  container: playlist / inline-size;
}

.playlist-header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacing-sm);
  padding: 0 var(--spacing-lg);
  /* One fixed height for all three pane headers, so they line up side by
     side whatever buttons each carries (or hides in Show Mode). */
  height: 60px;
  flex: 0 0 auto;
  box-sizing: border-box;
  border-bottom: 1px solid var(--color-border);
  background-color: var(--color-surface);
}

html.is-compact .playlist-header {
  height: 44px;
  padding: 0 var(--spacing-md);
}

.playlist-header h2 {
  font-size: 18px;
  font-weight: 600;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
  min-width: 0;
}

.playlist-header-right {
  display: flex;
  align-items: center;
  flex: 0 0 auto;
}

.playlist-actions {
  display: flex;
  gap: var(--spacing-sm);
}

/* A narrow pane keeps the icons and drops the labels, the same way the mixer
   and cart headers do — measured against the pane, not the window. */
@container playlist (max-width: 720px) {
  .playlist-actions :deep(.btn > span:not(.material-symbols-rounded)) { display: none; }
}


.missing-media-banner {
  display: flex;
  align-items: center;
  gap: var(--spacing-sm);
  padding: var(--spacing-xs) var(--spacing-md);
  /* The theme's warning colour, the same as the badge on each missing row. */
  background: color-mix(in srgb, var(--color-warning) 12%, transparent);
  border-bottom: 1px solid color-mix(in srgb, var(--color-warning) 40%, transparent);
  color: var(--color-text);
  font-size: 13px;

  > .material-symbols-rounded { color: var(--color-warning); font-size: 18px; }
  .missing-media-text { flex: 1; min-width: 0; }
}

.playlist-content {
  flex: 1;
  overflow-y: auto;
  padding: var(--spacing-md);
}

.empty-state {
  text-align: center;
  padding: var(--spacing-xxl);
  color: var(--color-text-secondary);
  
  p {
    margin-bottom: var(--spacing-sm);
  }
  
  .hint {
    font-size: 13px;
    font-style: italic;
  }
}

.item-list {
  display: flex;
  flex-direction: column;
  gap: calc(var(--spacing-xs) * var(--playlist-item-scale, 1));
}

.item-list-progress {
  padding: calc(var(--spacing-sm) * var(--playlist-item-scale, 1)) calc(var(--spacing-md) * var(--playlist-item-scale, 1));
  font-size: calc(12px * var(--playlist-item-scale, 1));
  color: var(--color-text-secondary);
  text-align: center;
  opacity: 0.7;
}
.playlist-title {
  display: flex;
  align-items: center;
  gap: var(--spacing-sm);
  min-width: 0;
}

</style>
