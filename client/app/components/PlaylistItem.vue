<template>
  <div
    class="playlist-item"
    :data-item-uuid="item.uuid"
    :class="{
      'is-selected': isSelected,
      'is-group': item.type === 'group',
      'is-audio': item.type === 'audio',
      'is-playing': isPlaying,
      'show-mode': showMode,
      'drag-over-top': dragPosition === 'top',
      'drag-over-bottom': dragPosition === 'bottom',
      'drag-over-group': dragPosition === 'group',
      'warning-yellow': warningState === 'yellow',
      'warning-orange': warningState === 'orange',
      'warning-red': warningState === 'red'
    }"
    :style="itemStyle"
    @dragover="handleDragOver"
    @dragleave="handleDragLeave"
    @drop="handleDrop"
  >
    <!-- Waveform background for audio items. We render the canvas as soon as
         the row is audio (not gated on item.waveform) so the IntersectionObserver
         can attach at mount; drawWaveform() bails when there are no peaks yet
         and the watcher on item.waveform.peaks redraws once data arrives. The
         old `&& item.waveform` gate left the canvas missing at mount, so the
         observer was never set up and waveforms that loaded asynchronously
         never rendered. -->
    <canvas
      v-if="item.type === 'audio'"
      ref="waveformCanvas"
      class="waveform-canvas"
    ></canvas>

    <!-- End-of-cue warning border. Rendered as an inset overlay so the thick
         border is drawn entirely within the item's own box and is never
         clipped by the scroll container's overflow: hidden. -->
    <div
      v-if="warningState"
      class="warning-border"
      :class="`warning-border--${warningState}`"
    ></div>

    <div
      class="item-content"
      @click="handleSelect"
      :draggable="!showMode"
      @dragstart="handleDragStart"
    >
      <!-- Progress bar for playing items (audio and groups) - only in header -->
      <div v-if="(isPlaying && item.type === 'audio') || (isGroupPlaying && item.type === 'group')" class="item-progress" :style="progressStyle"></div>
      
      <div class="item-left">
        <button 
          v-if="item.type === 'group'" 
          class="expand-btn"
          @click.stop="toggleExpand"
        >
          <span class="material-symbols-rounded">{{ isExpanded ? 'expand_more' : 'chevron_right' }}</span>
        </button>
        
        <span class="item-index">{{ indexDisplay }}</span>
        
        <span v-if="item.type === 'group'" class="item-icon">
          <span class="material-symbols-rounded">folder</span>
        </span>
        
        <span v-if="item.type !== 'group'" class="item-name" :class="{ 'is-peaking': isPeaking }">{{ item.displayName }}</span>
        <!-- A playing group says what is playing inside it without being
             opened: its own name, with the sounding cue under it. Collapsed
             only — once the group is open the child row states both, and
             repeating it in the header reads as two separate claims. -->
        <span v-else class="item-namecol">
          <span class="item-name" :class="{ 'is-peaking': isPeaking }">{{ item.displayName }}</span>
          <span
            v-if="groupNowPlaying && !isExpanded"
            class="item-nowplaying"
            :title="t('group.nowPlaying', { name: groupNowPlaying.name })"
          >{{ groupNowPlaying.name }}</span>
        </span>
        <span
          v-if="busBadge"
          class="bus-badge"
          :style="{ backgroundColor: busBadge.color }"
          :title="busBadge.title"
        ></span>
        <span
          v-if="mediaMissing"
          class="material-symbols-rounded media-missing-icon"
          :title="t('missingMedia.badge')"
          draggable="false"
          @click.stop
        >link_off</span>
        <span
          v-if="isPeaking"
          class="material-symbols-rounded peak-warning-icon"
          :title="t('properties.peakWarning')"
          draggable="false"
          @click.stop
        >bomb</span>

        <!-- Behavior indicators (for audio items) -->
        <div v-if="item.type === 'audio'" class="behavior-indicators">
          <!-- Start behavior -->
          <span
            v-if="item.startBehavior?.action === 'play-next'"
            class="material-symbols-rounded behavior-icon"
            :title="t('behaviors.startPlayNext')"
          >skip_next</span>
          <span
            v-else-if="item.startBehavior?.action === 'play-item'"
            class="material-symbols-rounded behavior-icon"
            :title="t('behaviors.startPlayItem')"
          >arrow_forward</span>
          <span
            v-else-if="item.startBehavior?.action === 'play-index'"
            class="material-symbols-rounded behavior-icon"
            :title="t('behaviors.startPlayIndex')"
          >arrow_forward</span>

          <!-- Ducking behavior -->
          <span
            v-if="item.duckingBehavior?.mode === 'duck-others'"
            class="material-symbols-rounded behavior-icon"
            :title="t('behaviors.duckingOthers')"
          >volume_down</span>

          <!-- Start Next segue marker -->
          <span
            v-if="item.startNextEnabled && (item.startNextTime ?? 0) > 0"
            class="material-symbols-rounded behavior-icon behavior-icon-segue"
            :title="t('behaviors.startNextMarker', { time: formatMarkerTime(item.startNextTime ?? 0) })"
          >flag</span>

          <!-- End behavior -->
          <span
            v-if="item.endBehavior?.action === 'next'"
            class="material-symbols-rounded behavior-icon"
            :title="t('behaviors.endPlayNext')"
          >skip_next</span>
          <span
            v-else-if="item.endBehavior?.action === 'goto-item'"
            class="material-symbols-rounded behavior-icon"
            :title="t('behaviors.endGotoItem')"
          >arrow_forward</span>
          <span
            v-else-if="item.endBehavior?.action === 'goto-index'"
            class="material-symbols-rounded behavior-icon"
            :title="t('behaviors.endGotoIndex')"
          >arrow_forward</span>
          <span
            v-else-if="item.endBehavior?.action === 'loop'"
            class="material-symbols-rounded behavior-icon"
            :title="t('behaviors.endLoop')"
          >replay</span>
        </div>
        
        <span v-if="isPlaying" class="status-pill playing">{{ t('status.playing') }}</span>
        <span v-else-if="isQueuedNext" class="status-pill up-next">{{ t('status.upNext') }}</span>
        <span v-if="isPreviewing" class="status-pill preview">{{ t('status.previewing') }}</span>
        <span v-if="item.type === 'audio'" class="item-duration">{{ durationDisplay }}</span>
        <!-- A group's run time, the sum of what it will play (#63): visible
             collapsed, so a walk-in or interval playlist can be sized at a
             glance. While it plays, the time left in the whole group. -->
        <!-- The time left over its position in the list, so the two numbers a
             collapsed group can answer — how long, and how far through — read
             as one block rather than competing for the same slot. -->
        <span
          v-else-if="item.type === 'group' && (groupDurationDisplay || groupNowPlaying)"
          class="item-timecol"
        >
          <span
            v-if="groupDurationDisplay"
            class="item-duration group-duration"
            :title="groupDurationTitle"
          >{{ groupDurationDisplay }}</span>
          <span
            v-if="groupNowPlaying && !isExpanded"
            class="item-counter"
            :title="t('group.trackPosition', {
              position: groupNowPlaying.position, total: groupNowPlaying.total })"
          >{{ groupNowPlaying.position }}/{{ groupNowPlaying.total }}</span>
        </span>

        <!-- In Show Mode the live-playback actions (play/stop, set-as-next)
             and preview remain — preview is useful pre-show too; edit and
             delete are edit affordances and stay hidden so the row is a big,
             safe touch target. -->
        <div class="item-actions">
          <ActionButton
            v-if="item.type === 'audio'"
            :icon="'headphones'"
            :highlight-color="isPreviewing ? 'var(--color-accent)' : 'var(--color-success)'"
            :is-active="isPreviewing"
            class="action-preview"
            :class="{ 'no-device': !previewReady }"
            context="Playlist"
            @click.stop="isPreviewing ? handleStopPreview() : handleStartPreview()"
            :title="isPreviewing ? t('actions.stopPreview') : (previewReady ? t('actions.preview') : t('actions.previewNoBus'))"
          />
          <ActionButton
            :icon="isPlaying ? 'stop' : 'play_arrow'"
            :highlight-color="isPlaying ? 'var(--color-danger)' : 'var(--color-success)'"
            context="Playlist"
            @click.stop="isPlaying ? handleStop() : handlePlay()"
            :title="isPlaying ? t('actions.stop') : t('actions.play')"
          />
          <ActionButton
            icon="fast_forward"
            highlight-color="var(--color-warning)"
            active-text-color="black"
            :is-active="isManuallyQueued"
            context="Playlist"
            @click.stop="handleSetAsNext"
            :title="t('actions.setAsNext')"
          />
          <ActionButton
            v-if="!showMode"
            icon="settings"
            highlight-color="var(--color-accent)"
            context="Playlist"
            @click.stop="handleEdit"
            :title="t('actions.edit')"
          />
          <ActionButton
            v-if="!showMode"
            icon="delete"
            highlight-color="var(--color-danger)"
            context="Playlist"
            @click.stop="handleDelete"
            :title="t('actions.delete')"
          />
        </div>
      </div>
      
      
    </div>
    
    <div v-if="item.type === 'group' && isExpanded && item.children.length > 0" class="group-children">
      <PlaylistItem
        v-for="child in item.children"
        :key="child.uuid"
        :item="child"
        :depth="depth + 1"
      />
    </div>
  </div>
</template>

<script setup lang="ts">
import { v4 as uuidv4 } from 'uuid';
import type { AudioItem, GroupItem, BaseItem } from '~/types/project';
import ActionButton from './ActionButton.vue';
import { useOutputTarget, METER_COLORS } from '~/composables/useOutputTarget';
import { calculatePerceivedLoudness } from '~/utils/audio';
import { runTime, formatRunTime } from '~/utils/groupTiming';
import { drawRowWaveform } from '~/utils/rowWaveform';
import { keepingGotoTargets } from '~/utils/tabs';

const props = defineProps<{
  item: AudioItem | GroupItem;
  depth: number;
}>();

const {
  selectedItem,
  selectedItems,
  toggleItemSelection,
  openItemProperties,
  removeItem,
  requestDeleteFromButton,
  findItemByUuid,
  currentProject,
  waveformUpdateKey,
  triggerWaveformUpdate,
  formatItemIndex,
} = useProject();

// mm:ss position of the Start Next marker, for the badge tooltip.
const formatMarkerTime = (seconds: number): string => {
  const mins = Math.floor(seconds / 60);
  const secs = Math.floor(seconds % 60);
  return `${mins}:${secs.toString().padStart(2, '0')}`;
};
const { levels: outputTargetLevels } = useOutputTarget();
const { playCue, stopCue, activeCues, activeGroups, triggerGroup, nextItemOverrideUuid, autoNextItemUuid, setNextItem } = useAudioEngine();
const { t } = useLocalization();
const { uiMode } = useUiMode();

// Show Mode strips edit affordances (preview/edit/delete + drag) and scales the
// row up for touch, while keeping waveform, colour, duration, behaviour flags
// and warnings identical to edit mode.
const showMode = computed(() => uiMode.value === 'playback');

// D19: rows with an EXPLICIT busId of their own get a small coloured dot.
// Inherited routing is intentionally not badged here — it shows in
// PropertiesPanel's "Inheriting: ..." readout instead. Reads colour straight
// from the shared server-broadcast `buses` state (not a local copy), so a
// recolour elsewhere (G1) or a `buses_patched` refresh repaints this badge
// automatically with no extra wiring.
const _server = useLiveplayServer();
const busBadge = computed(() => {
  const busId = (props.item as any).busId;
  if (!busId) return null;
  const bus = (_server.buses ?? []).find((b: any) => b.id === busId);
  if (!bus) {
    // Stale assignment — the bus was deleted. Never block rendering; just
    // show it as unrouted rather than throwing or hiding the row.
    return { color: 'var(--color-text-disabled)', title: t('playlist.busRoutedMissing') };
  }
  return { color: bus.color, title: t('playlist.busRouted', { name: bus.name }) };
});

const { isRevealed, forgetReveal } = usePlaylistReveal();

// A group is open either because the operator left it open (persisted on the
// item) or because the playlist is temporarily holding it open to expose an
// off-screen selection. Derived rather than a local ref: the reveal is driven
// from outside this component, and a ref seeded from the prop at mount would
// never see it.
const isExpanded = computed(() =>
  props.item.type === 'group' && (props.item.isExpanded || isRevealed(props.item.uuid)),
);
const waveformCanvas = ref<HTMLCanvasElement | null>(null);
const dragPosition = ref<'top' | 'bottom' | 'group' | null>(null);

const isSelected = computed(() => selectedItems.value.has(props.item.uuid));
const isPlaying = computed(() => activeCues.value.has(props.item.uuid));
// Manual override — drives the button highlight and toggle behaviour
const isManuallyQueued = computed(() => nextItemOverrideUuid.value === props.item.uuid);
// Effective "up next" — manual override wins; falls back to auto-derived from end behavior
const isQueuedNext = computed(() => {
  if (nextItemOverrideUuid.value) return nextItemOverrideUuid.value === props.item.uuid;
  return autoNextItemUuid.value === props.item.uuid;
});
const isGroupPlaying = computed(() => props.item.type === 'group' && activeGroups.value.has(props.item.uuid));

const indexDisplay = computed(() => {
  return formatItemIndex(props.item.index);
});

// True when the item's effective loudness is significantly above the
// recommended target for the active output target. Reactive: recomputes
// whenever the output target or volume changes mid-session.
// The server can't find this item's media file (issue #80).
const { isMissing } = useMissingMedia();
const mediaMissing = computed(() => props.item.type === 'audio' && isMissing(props.item.uuid));

const isPeaking = computed(() => {
  if (props.item.type !== 'audio') return false;
  const audio = props.item as AudioItem;
  const peaks = audio.waveform?.peaks;
  if (!peaks || peaks.length === 0) return false;

  const duration = audio.duration || 0;
  const inPoint  = audio.inPoint  || 0;
  const outPoint = audio.outPoint || duration;
  const startIdx = duration > 0 ? Math.floor((inPoint  / duration) * peaks.length) : 0;
  const endIdx   = duration > 0 ? Math.ceil ((outPoint / duration) * peaks.length) : peaks.length;

  const intrinsicLoudness = calculatePerceivedLoudness(peaks, startIdx, endIdx);
  const volume = audio.volume ?? 1;
  const volumeDb = volume > 0 ? 20 * Math.log10(volume) : -60;
  const effectiveLoudness = intrinsicLoudness + volumeDb;

  return effectiveLoudness > outputTargetLevels.value.autoVolumeTargetDb + 3;
});

const groupRunTime = computed(() =>
  props.item.type === 'group' ? runTime(props.item as GroupItem) : null);
const groupDurationDisplay = computed(() => {
  const total = groupRunTime.value;
  if (!total) return '';
  const live = activeGroups.value.get(props.item.uuid);
  if (live) return `-${formatRunTime(live.remaining)}${live.indefinite ? '+' : ''}`;
  if (total.seconds <= 0 && !total.indefinite) return '';
  return `${formatRunTime(total.seconds)}${total.indefinite ? '+' : ''}`;
});
const groupDurationTitle = computed(() => {
  const total = groupRunTime.value;
  if (!total) return '';
  const live = activeGroups.value.get(props.item.uuid);
  const parts = [t('group.runTime', { time: formatRunTime(total.seconds) })];
  if (live) parts.push(t('group.remaining', { time: formatRunTime(live.remaining) }));
  if (total.indefinite) parts.push(t('group.containsLoop'));
  return parts.join(' · ');
});

// Which of a playing group's children is the one making the sound, and where
// it sits in the list. A collapsed group otherwise says only that something
// inside it is playing, which on a twenty-cue interval playlist is most of the
// question left unanswered.
//
// Counted over DIRECT children rather than audio descendants, because the
// number is there to be read against the list the operator sees when they open
// the group — "4 / 11" has to mean the fourth row, not the fourth audio file
// somewhere inside a nested one. A nested group therefore counts as one entry
// and is located by whether anything inside it is playing.
//
// First match in list order wins. A play-all group has several children going
// at once, and the first is the one the operator queued.
const groupNowPlaying = computed(() => {
  if (props.item.type !== 'group' || !isGroupPlaying.value) return null;
  const children = (props.item as GroupItem).children;
  const sounding = (it: AudioItem | GroupItem): boolean =>
    it.type === 'group'
      ? (it as GroupItem).children.some(sounding)
      : activeCues.value.has(it.uuid);
  const i = children.findIndex(sounding);
  if (i < 0) return null;
  return { position: i + 1, total: children.length, name: children[i]!.displayName };
});

const durationDisplay = computed(() => {
  if (props.item.type !== 'audio') return '';
  
  const audioItem = props.item as AudioItem;
  
  // If playing, show countdown
  if (isPlaying.value) {
    const timeRemaining = playbackDuration.value - currentPlaybackTime.value;
    const totalSeconds = Math.floor(timeRemaining);
    const hours = Math.floor(totalSeconds / 3600);
    const minutes = Math.floor((totalSeconds % 3600) / 60);
    const seconds = totalSeconds % 60;
    
    if (hours > 0) {
      return `-${hours}:${minutes.toString().padStart(2, '0')}:${seconds.toString().padStart(2, '0')}`;
    } else {
      return `-${minutes}:${seconds.toString().padStart(2, '0')}`;
    }
  }
  
  // Otherwise show trimmed duration
  const totalDuration = audioItem.duration;
  const inPoint = audioItem.inPoint || 0;
  const outPoint = audioItem.outPoint || totalDuration;
  const trimmedDuration = outPoint - inPoint;
  
  const totalSeconds = Math.floor(trimmedDuration);
  const hours = Math.floor(totalSeconds / 3600);
  const minutes = Math.floor((totalSeconds % 3600) / 60);
  const seconds = totalSeconds % 60;
  
  if (hours > 0) {
    return `${hours}:${minutes.toString().padStart(2, '0')}:${seconds.toString().padStart(2, '0')}`;
  } else {
    return `${minutes}:${seconds.toString().padStart(2, '0')}`;
  }
});

// Draw waveform (the shared row drawing, utils/rowWaveform.ts)
const drawWaveform = () => {
  if (!waveformCanvas.value || props.item.type !== 'audio') return;
  drawRowWaveform(waveformCanvas.value, props.item as AudioItem);
};

// Redraw waveform when component mounts or updates.
// Performance: with 80+ items on screen we MUST avoid creating expensive
// observers and timers for every single item up-front. We use a single
// IntersectionObserver per component that only draws when the item is in
// the viewport, and skip the redundant ResizeObserver + 2-second polling
// loop that the old client used.
let resizeObserver: ResizeObserver | null = null;
let intersectionObserver: IntersectionObserver | null = null;
let isVisible = false;
let hasDrawnOnce = false;

function ensureDraw() {
  if (!isVisible) return;
  if (props.item.type !== 'audio') return;
  hasDrawnOnce = true;
  drawWaveform();
}

onMounted(() => {
  if (props.item.type !== 'audio' || !waveformCanvas.value) return;

  // Defer the first canvas draw until the item scrolls into view. The
  // IntersectionObserver also makes sure off-screen items don't redraw
  // when their props change.
  intersectionObserver = new IntersectionObserver((entries) => {
    for (const e of entries) {
      const wasVisible = isVisible;
      isVisible = e.isIntersecting;
      if (isVisible && !hasDrawnOnce) {
        nextTick(ensureDraw);
      } else if (isVisible && !wasVisible) {
        // Re-entering viewport — redraw in case the canvas was resized
        // while hidden.
        nextTick(ensureDraw);
      }
    }
  }, { rootMargin: '200px' });   // pre-render a bit before they enter view
  intersectionObserver.observe(waveformCanvas.value);

  // Single ResizeObserver per visible item only.
  resizeObserver = new ResizeObserver(() => {
    if (isVisible) drawWaveform();
  });
  resizeObserver.observe(waveformCanvas.value);
});

onUnmounted(() => {
  if (resizeObserver) {
    resizeObserver.disconnect();
    resizeObserver = null;
  }
  if (intersectionObserver) {
    intersectionObserver.disconnect();
    intersectionObserver = null;
  }
});

// NOTE: The old per-item 2-second waveform polling (with saveProject() on
// every fire) has been removed. With 80+ items in a project that was 80
// concurrent setIntervals + 80 saveProject calls — the main reason the
// UI froze on load. Server-owned waveforms now come down with the
// project document, or via /api/waveform/<cueId> on demand.
//
// Likewise the deep-watch on props.item used to redraw the canvas on
// every reactive change anywhere in the item tree — including volume,
// inPoint, outPoint, AND any unrelated reactivity bumps. We replace it
// with shallow watches on the specific fields that change waveform
// rendering, and skip drawing when the item is not visible.
watch([
  () => (props.item as AudioItem | GroupItem).color,
  () => (props.item as AudioItem).inPoint,
  () => (props.item as AudioItem).outPoint,
  () => (props.item as AudioItem).waveform?.peaks,
  // The composite shape (rowWaveform.ts): fades and volume automation.
  () => (props.item as AudioItem).playFade,
  () => (props.item as AudioItem).stopFade,
  () => (props.item as AudioItem).crossFade,
  () => (props.item as AudioItem).volumeAutomation,
], () => {
  if (isVisible && props.item.type === 'audio') nextTick(drawWaveform);
});

// Global "redraw all waveforms" trigger — still respected, but no-ops for
// off-screen items thanks to the visibility check.
watch(() => waveformUpdateKey.value, () => {
  if (isVisible && props.item.type === 'audio') nextTick(drawWaveform);
});

// Playback progress is derived directly from the reactive activeCues /
// activeGroups maps so meter updates from the server propagate without an
// interval. The previous design captured `cue` in a setInterval closure and
// went stale the moment upsertActiveCue() replaced the entry (e.g. a second
// cue_state edge during FadingIn→Playing, a playback_snapshot rebroadcast,
// or any duck event), which is what caused the item-row progress to freeze
// while the Active Cue panel — which always re-reads the map — kept ticking.
const currentPlaybackTime = computed(() => {
  if (props.item.type === 'audio') {
    const cue = activeCues.value.get(props.item.uuid);
    return cue ? cue.currentTime : 0;
  }
  if (props.item.type === 'group') {
    const g = activeGroups.value.get(props.item.uuid);
    return g ? g.currentTime : 0;
  }
  return 0;
});
const playbackDuration = computed(() => {
  if (props.item.type === 'audio') {
    const cue = activeCues.value.get(props.item.uuid);
    return cue ? cue.duration : 0;
  }
  if (props.item.type === 'group') {
    const g = activeGroups.value.get(props.item.uuid);
    return g ? g.totalDuration : 0;
  }
  return 0;
});
const playbackProgress = computed(() => {
  const d = playbackDuration.value;
  if (d <= 0) return 0;
  return Math.min((currentPlaybackTime.value / d) * 100, 100);
});

// Warning state based on time remaining
const warningState = computed(() => {
  if (!isPlaying.value || props.item.type !== 'audio') return null;
  const d = playbackDuration.value;
  if (d <= 0) return null;
  const timeRemaining = d - currentPlaybackTime.value;
  if (timeRemaining <= 5) return 'red';
  if (timeRemaining <= 10) return 'orange';
  if (timeRemaining <= 30) return 'yellow';
  return null;
});

// Helper to convert hex to rgba
const hexToRgba = (hex: string, alpha: number) => {
  // A cue made through the API may have no colour, or not a #rrggbb one:
  // that must not stop the whole list drawing.
  if (typeof hex !== 'string' || !/^#[0-9a-f]{6}/i.test(hex)) hex = '#808080';
  const r = parseInt(hex.slice(1, 3), 16);
  const g = parseInt(hex.slice(3, 5), 16);
  const b = parseInt(hex.slice(5, 7), 16);
  return `rgba(${r}, ${g}, ${b}, ${alpha})`;
};

const itemStyle = computed(() => {
  const styles: any = {
    marginLeft: `${props.depth * 24}px`,
  };
  
  if (isPlaying.value || isGroupPlaying.value) {
    // Playing: 50% opacity background
    styles.backgroundColor = hexToRgba(props.item.color, 0.5);
  } else {
    // Inactive: 25% opacity background
    styles.backgroundColor = hexToRgba(props.item.color, 0.25);
  }
  
  return styles;
});

const progressStyle = computed(() => {
  return {
    width: `${playbackProgress.value}%`,
    backgroundColor: hexToRgba(props.item.color, 0.75),
  };
});

const handleSelect = (event: MouseEvent) => {
  // Rows are not selectable in Show Mode — it's a playback surface, not an
  // editing list, and selection drives edit-only affordances (properties
  // panel, delete) that are already hidden here.
  if (showMode.value) return;
  toggleItemSelection(props.item.uuid, event.ctrlKey || event.metaKey, event.shiftKey);
};

const handlePlay = () => {
  if (props.item.type === 'audio') {
    playCue(props.item as AudioItem);
  } else if (props.item.type === 'group') {
    triggerGroup(props.item);
  }
};

const handleStop = () => {
  stopCue(props.item.uuid);
};

const handleEdit = () => {
  openItemProperties(props.item.uuid);
};

// ---- Preview (pre-listen) handlers -------------------------------------
// Preview routes the cue through the configured preview device (typically
// headphones) without disturbing main project playback. The previewing
// state is owned by the server (only one preview at a time); the client
// reads it from useProject().previewItemUuid.
const { previewItemUuid, startPreview, stopPreview } = useProject();
const isPreviewing = computed(() =>
  previewItemUuid.value === props.item.uuid,
);
// Pre-listen lands on the preview-role bus (D24), so the button is live only
// when that bus reaches hardware. Before the first /api/buses fetch the list
// is empty, which reads as "not ready" — the composable fetches on connect.
// When there is nowhere to listen, the button opens the mixer so the fix is
// one click away (D30); the class name `no-device` is kept for the CSS hook.
const previewBusStore = useLiveplayServer();
const previewReady = computed(() => !!previewBusStore.buses.find(b => b.preview)?.bound);
const { showPane } = useWorkspaceLayout();
const handleStartPreview = () => {
  if (props.item.type !== 'audio') return;
  if (!previewReady.value) {
    showPane('mixer');
    return;
  }
  startPreview(props.item.uuid);
};
const handleStopPreview = () => {
  stopPreview();
};

const handleSetAsNext = () => {
  if (isManuallyQueued.value) {
    setNextItem(null);
  } else {
    setNextItem(props.item.uuid);
  }
};

const handleDelete = () => {
  // When this item is part of a multi-selection, defer to the confirm dialog
  // (Delete N Selected / Delete Only this / Cancel). Otherwise fall back to
  // the simple single-item confirmation.
  if (requestDeleteFromButton(props.item.uuid)) return;
  if (confirm(t('actions.confirmDelete', { name: props.item.displayName }))) {
    removeItem(props.item.uuid);
    useProject().saveProject();
  }
};

const toggleExpand = () => {
  if (props.item.type !== 'group') return;
  const open = isExpanded.value;
  // Collapsing by hand also drops any temporary reveal — otherwise a group
  // still holding the selection would spring straight back open.
  if (open) forgetReveal(props.item.uuid);
  props.item.isExpanded = !open;
};

const handleDragStart = (e: DragEvent) => {
  if (e.dataTransfer) {
    e.dataTransfer.effectAllowed = 'move';
    e.dataTransfer.setData('item-uuid', props.item.uuid);
    e.dataTransfer.setData('item-depth', props.depth.toString());
    
    // If this item is part of a multi-selection, store all selected UUIDs
    if (selectedItems.value.has(props.item.uuid) && selectedItems.value.size > 1) {
      const selectedUuids = Array.from(selectedItems.value);
      e.dataTransfer.setData('selected-items', JSON.stringify(selectedUuids));
    }
  }
};

const handleDragOver = (e: DragEvent) => {
  e.preventDefault();
  e.stopPropagation();
  if (!e.dataTransfer) return;
  
  e.dataTransfer.dropEffect = 'move';
  
  // Determine drop position based on mouse position
  const rect = (e.currentTarget as HTMLElement).getBoundingClientRect();
  const y = e.clientY - rect.top;
  const height = rect.height;
  
  if (props.item.type === 'group' && y > height * 0.3 && y < height * 0.7) {
    // Middle third of group = drop inside
    dragPosition.value = 'group';
  } else if (y < height / 2) {
    // Top half = insert before
    dragPosition.value = 'top';
  } else {
    // Bottom half = insert after
    dragPosition.value = 'bottom';
  }
};

const handleDragLeave = () => {
  dragPosition.value = null;
};

const handleDrop = (e: DragEvent) => {
  e.preventDefault();
  dragPosition.value = null;
  // Audio files from the desktop are the playlist's to import, wherever on it
  // they are let go.
  if (e.dataTransfer?.files.length) return;
  e.stopPropagation();

  // Rows are read-only in Show Mode — no reordering or import drops.
  if (showMode.value) return;
  if (!e.dataTransfer || !currentProject.value) return;

  // A cart slot dragged onto the playlist → promote it to an independent
  // playlist item (fresh uuid) and free the cart slot. A cart cue is a
  // self-contained copy, so this mirrors the playlist→cart clone in reverse
  // (rather than sharing one identity across both lists). Detected via the
  // 'cart-slot' payload that only CartSlot sets.
  if (e.dataTransfer.getData('cart-slot')) {
    const cartUuid = e.dataTransfer.getData('item-uuid');
    const cartSrc = findItemByUuid(cartUuid);
    if (!cartSrc || cartSrc.type !== 'audio') return;

    const clone: AudioItem = { ...(cartSrc as AudioItem), uuid: uuidv4() } as AudioItem;

    const rect = (e.currentTarget as HTMLElement).getBoundingClientRect();
    const y = e.clientY - rect.top;
    const height = rect.height;
    const { updateIndices, deleteCartItems } = useProject();
    const project = currentProject.value;

    // The cues after the drop move down one: a "go to index" aimed at one of
    // them follows it, as for add and paste (N-C14).
    keepingGotoTargets(project.items, findItemByIndex, () => {
      if (props.item.type === 'group' && y > height * 0.3 && y < height * 0.7) {
        const groupItem = props.item as GroupItem;
        groupItem.children.push(clone);
        updateIndices(groupItem.children, groupItem.index);
      } else {
        const insertAfter = y >= height / 2;
        let parentArray = project.items;
        let parentIndex: number[] = [];
        if (props.item.index.length > 1) {
          const parentGroup = findItemByIndex(props.item.index.slice(0, -1));
          if (parentGroup && parentGroup.type === 'group') {
            parentArray = (parentGroup as GroupItem).children;
            parentIndex = (parentGroup as GroupItem).index;
          }
        }
        const pos = parentArray.findIndex(i => i.uuid === props.item.uuid);
        if (parentArray === project.items) clone.tabId = props.item.tabId;
        parentArray.splice(insertAfter ? pos + 1 : pos, 0, clone);
        updateIndices(parentArray, parentIndex);
      }
    }, findItemByUuid);

    // Unassign the originating cart slot (also persists via saveProject).
    deleteCartItems([cartUuid]);
    return;
  }

  const draggedUuid = e.dataTransfer.getData('item-uuid');
  if (!draggedUuid || draggedUuid === props.item.uuid) return;
  
  // Check if we're dragging multiple items. Guard the parse: a foreign or
  // corrupt drag payload would otherwise throw and abort the whole drop.
  const selectedItemsData = e.dataTransfer.getData('selected-items');
  let itemsToMove: string[] = [draggedUuid];
  if (selectedItemsData) {
    try {
      const parsed = JSON.parse(selectedItemsData);
      if (Array.isArray(parsed) && parsed.length > 0) itemsToMove = parsed;
    } catch {
      // Keep the single-item fallback.
    }
  }
  
  // Don't drop onto one of the items being moved
  if (itemsToMove.includes(props.item.uuid)) return;
  
  // Collect all items to move (in their current order)
  const allProjectItems = getAllItemsFlattened(currentProject.value.items);
  const itemObjects = itemsToMove
    .map(uuid => findItemByUuid(uuid))
    .filter(item => item !== null);

  if (itemObjects.length === 0) return;

  // A group can't go inside itself. Dropped on one of its own cues, it was
  // taken out of the playlist and then put into its own child, and it
  // vanished with everything in it.
  if (itemObjects.some(item => item?.type === 'group' && groupContains(item as GroupItem, props.item.uuid))) return;

  // Determine insertion point, before anything is removed: removing re-numbers
  // the playlist, so the target's parent is held as the list itself rather
  // than looked up by an index that may have moved.
  const rect = (e.currentTarget as HTMLElement).getBoundingClientRect();
  const y = e.clientY - rect.top;
  const height = rect.height;
  const intoGroup = props.item.type === 'group' && y > height * 0.3 && y < height * 0.7;
  const target = findParentOf(props.item.uuid, currentProject.value.items, null);
  if (!target) return;

  // The whole move, out and back in, is one change to every "go to index"
  // target: each follows the cue it pointed at to wherever it ends up.
  // Taking the cues out re-aimed the targets on its own and the insert then
  // shifted them again, so after dragging B below C a cue aimed at D went to
  // B (R2-04). keepingGotoTargets resolves by uuid at the end, so the ones
  // removeItem applies on the way are simply overwritten.
  const project = currentProject.value;
  const { updateIndices } = useProject();
  keepingGotoTargets(project.items, findItemByIndex, () => {
    // Remove all items from their current locations (in reverse order to maintain indices)
    for (let i = itemObjects.length - 1; i >= 0; i--) {
      const item = itemObjects[i];
      if (item) {
        removeItem(item.uuid);
      }
    }

    if (intoGroup) {
      // Drop inside group
      const groupItem = props.item as GroupItem;
      itemObjects.forEach(item => {
        if (item) {
          groupItem.children.push(item);
        }
      });
      updateIndices(groupItem.children, groupItem.index);
    } else {
      // Insert before/after the target, in the list found above. The group's
      // index is read now: removing may have re-numbered it.
      const insertAfter = y >= height / 2;
      const parentArray = target.list;
      const parentIndex = target.group ? target.group.index : [];

      // Find position in parent array
      const itemPosInArray = parentArray.findIndex(i => i.uuid === props.item.uuid);
      const insertPos = insertAfter ? itemPosInArray + 1 : itemPosInArray;

      // Insert all items at the position
      itemObjects.forEach((item, idx) => {
        if (item) {
          if (parentArray === project.items) item.tabId = props.item.tabId;
          parentArray.splice(insertPos + idx, 0, item);
        }
      });

      // Update all indices
      updateIndices(parentArray, parentIndex);
    }
  }, findItemByUuid);

  // Save project
  const { saveProject } = useProject();
  saveProject();
};

// Helper to get all items flattened
const getAllItemsFlattened = (items: (AudioItem | GroupItem)[]): (AudioItem | GroupItem)[] => {
  const result: (AudioItem | GroupItem)[] = [];
  for (const item of items) {
    result.push(item);
    if (item.type === 'group') {
      const groupItem = item as GroupItem;
      result.push(...getAllItemsFlattened(groupItem.children));
    }
  }
  return result;
};

// Whether `uuid` is anywhere inside `group`, at any depth.
const groupContains = (group: GroupItem, uuid: string): boolean =>
  group.children.some(c => c.uuid === uuid || (c.type === 'group' && groupContains(c as GroupItem, uuid)));

// The list an item sits in, and the group that list belongs to (null at the top).
const findParentOf = (
  uuid: string,
  list: (AudioItem | GroupItem)[],
  group: GroupItem | null,
): { list: (AudioItem | GroupItem)[]; group: GroupItem | null } | null => {
  for (const it of list) {
    if (it.uuid === uuid) return { list, group };
    if (it.type === 'group') {
      const hit = findParentOf(uuid, (it as GroupItem).children, it as GroupItem);
      if (hit) return hit;
    }
  }
  return null;
};

// Helper to find item by index
const findItemByIndex = (index: number[]): AudioItem | GroupItem | null => {
  if (!currentProject.value) return null;
  
  let current: any = { children: currentProject.value.items };
  for (const i of index) {
    if (!current.children || !current.children[i]) return null;
    current = current.children[i];
  }
  return current;
};
</script>

<style scoped>
.playlist-item {
  border-radius: var(--border-radius-sm);
  margin-bottom: calc(var(--spacing-xs) * var(--playlist-item-scale, 1));
  transition: all var(--transition-fast);
  position: relative;
  overflow: hidden;
  
  &.is-selected {
    box-shadow: 0 0 0 2px var(--color-accent);
  }
  
  &.drag-over-top::before {
    content: '';
    position: absolute;
    top: 0;
    left: 0;
    right: 0;
    height: 3px;
    background-color: var(--color-accent);
    z-index: 10;
  }
  
  &.drag-over-bottom::after {
    content: '';
    position: absolute;
    bottom: 0;
    left: 0;
    right: 0;
    height: 3px;
    background-color: var(--color-accent);
    z-index: 10;
  }
  
  &.drag-over-group {
    box-shadow: inset 0 0 0 3px var(--color-accent);
  }
}

/* Solid 4px end-of-cue warning border. Inset overlay sitting above the
   waveform/progress layers (z-index 10) and pinned inside the item box so it
   cannot be clipped by the scroll container. */
.warning-border {
  position: absolute;
  inset: 0;
  z-index: 10;
  pointer-events: none;
  border: 4px solid transparent;
  border-radius: var(--border-radius-sm);

  /* Blink rates mirror the ProjectHeader silence-warning banner so the border
     and banner pulse in sync (yellow ≤30s, orange ≤10s, red ≤5s). */
  &.warning-border--yellow {
    border-color: rgb(255, 193, 7);
    animation: warning-border-flash 2s ease-in-out infinite;
  }

  &.warning-border--orange {
    border-color: rgb(255, 152, 0);
    animation: warning-border-flash 1s ease-in-out infinite;
  }

  &.warning-border--red {
    border-color: rgb(244, 67, 54);
    animation: warning-border-flash 0.5s ease-in-out infinite;
  }
}

@keyframes warning-border-flash {
  0%, 100% { opacity: 0; }
  50% { opacity: 1; }
}

.waveform-canvas {
  position: absolute;
  top: 0;
  left: 0;
  width: 100%;
  height: 100%;
  pointer-events: none;
  z-index: 1;
  color: var(--color-text-primary);
  opacity: 0.1; /* Control opacity at canvas level instead of individual bars */
}

.item-progress {
  position: absolute;
  top: 0;
  left: 0;
  height: 100%;
  transition: width 100ms linear;
  pointer-events: none;
  z-index: 2;
}

.item-content {
  display: flex;
  align-items: center;
  justify-content: space-between;
  font-size: calc(1rem * var(--playlist-item-scale, 1));
  padding: calc(var(--spacing-sm) * var(--playlist-item-scale, 1)) calc(var(--spacing-md) * var(--playlist-item-scale, 1));
  min-height: calc(44px * var(--playlist-item-scale, 1));
  position: relative;
  z-index: 5;
  cursor: pointer;
}

.item-left {
  display: flex;
  align-items: center;
  gap: calc(var(--spacing-sm) * var(--playlist-item-scale, 1));
  flex: 1;
  z-index: 5;
  min-width: 0;
}

/* A collapsed, playing group stacks two lines on each side: its own name over
   the cue that is sounding, and the time left over that cue's position in the
   list. The columns carry the flex behaviour the single elements used to have
   — flex:1 and min-width:0 on the left so the names still ellipsis rather than
   push the row wide, and the duration's horizontal margin moved out to the
   column so the two lines share one gutter instead of one line owning it. */
.item-namecol {
  display: flex;
  flex-direction: column;
  justify-content: center;
  flex: 1;
  min-width: 0;
}
.item-namecol .item-name { flex: 0 0 auto; }
.item-nowplaying {
  font-size: 1em;
  font-weight: 500;
  color: var(--color-text-secondary);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}
.item-timecol {
  display: flex;
  flex-direction: column;
  align-items: flex-end;
  justify-content: center;
  margin: 0 calc(var(--spacing-sm) * var(--playlist-item-scale, 1));
}
.item-timecol .item-duration { margin: 0; }
/* tabular-nums so the counter does not jitter sideways as it counts up, the
   same reason the duration beside it is a fixed-width column. */
.item-counter {
  font-size: 1em;
  color: var(--color-text-secondary);
  font-variant-numeric: tabular-nums;
  white-space: nowrap;
}

.expand-btn {
  width: calc(20px * var(--playlist-item-scale, 1));
  height: calc(20px * var(--playlist-item-scale, 1));
  display: flex;
  align-items: center;
  justify-content: center;
  font-size: calc(12px * var(--playlist-item-scale, 1));
  color: var(--color-text-secondary);
  
  &:hover {
    color: var(--color-text-primary);
  }
}

.item-index {
  font-size: 12px;
  font-size: 1.5em;
  color: var(--color-text-secondary);
  min-width: calc(40px * var(--playlist-item-scale, 1));
}

.item-icon {
  display: flex;
  align-items: center;
  justify-content: center;
  color: var(--color-text-secondary);
  
  .material-symbols-rounded {
    font-size: calc(20px * var(--playlist-item-scale, 1));
  }
}

.item-name {
  font-weight: 700;
  font-size: 1.5em;
  flex: 1;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  color: var(--color-text-primary);

  &.is-peaking {
    color: #ff3b5c;
  }
}

/* The theme's warning colour, and sized with the row like the icons beside it. */
.media-missing-icon {
  font-size: calc(18px * var(--playlist-item-scale, 1));
  color: var(--color-warning);
  flex-shrink: 0;
  cursor: help;
  line-height: 1;
}

.peak-warning-icon {
  font-size: calc(18px * var(--playlist-item-scale, 1));
  color: #ff3b5c;
  flex-shrink: 0;
  cursor: help;
  line-height: 1;
}

/* D19: bus-routing badge — a small coloured dot shown only when the row
   carries an EXPLICIT busId of its own (never for inherited routing). */
.bus-badge {
  width: calc(8px * var(--playlist-item-scale, 1));
  height: calc(8px * var(--playlist-item-scale, 1));
  border-radius: 50%;
  flex-shrink: 0;
  cursor: help;
}

.item-duration {
  font-size: 1.5em;
  color: var(--color-text-secondary);
  margin: 0;
  white-space: nowrap;
  /* Fixed-width, right-aligned column so the leading "-" shown during the
     playing countdown widens the text without shoving the flags around, and
     so the duration lines up vertically from row to row. */
  min-width: 3.5em;
  text-align: right;
  flex-shrink: 0;
}

.behavior-indicators {
  display: flex;
  gap: calc(2px * var(--playlist-item-scale, 1));
  align-items: center;
  flex-shrink: 0;

  .behavior-icon {
    font-size: calc(14px * var(--playlist-item-scale, 1));
    color: var(--color-text-secondary);
    opacity: 0.7;
  }

  .behavior-icon-segue {
    color: rgb(22, 163, 74);
    opacity: 0.9;
  }
}

.status-pill {
  display: inline-flex;
  align-items: center;
  padding: calc(2px * var(--playlist-item-scale, 1)) calc(8px * var(--playlist-item-scale, 1));
  border-radius: 2px;
  font-size: calc(14px * var(--playlist-item-scale, 1));
  font-weight: 600;
  white-space: nowrap;
  flex-shrink: 0;
  height: calc(30px * var(--playlist-item-scale, 1));

  &.playing {
    background-color: var(--color-danger);
    color: white;
  }

  &.up-next {
    background-color: var(--color-warning);
    color: black;
  }

  &.preview {
    background-color: var(--color-success);
    color: black;
    display: inline-flex;
    align-items: center;
    gap: 4px;
  }
}

.item-actions {
  display: flex;
  gap: calc(var(--spacing-xs) * var(--playlist-item-scale, 1));
  z-index: 5;
  flex-shrink: 0;
}

.no-device {
  opacity: 0.4;
}

.group-children {
  padding-left: calc(var(--spacing-md) * var(--playlist-item-scale, 1));
}

.playlist-item :deep(.action-btn--playlist) {
  width: calc(32px * var(--playlist-item-scale, 1));
  height: calc(32px * var(--playlist-item-scale, 1));

  .material-symbols-rounded {
    font-size: calc(18px * var(--playlist-item-scale, 1));
  }
}

/* ------------------------------------------------------------------ */
/* Show Mode — larger, touch-friendly rows. Same content, bigger hit  */
/* areas: taller rows, bigger name/duration text, and chunky play/    */
/* stop / set-next buttons. Waveform, colour tint, flags and warnings  */
/* are untouched so the row still reads exactly like the editor.       */
/* ------------------------------------------------------------------ */
.playlist-item.show-mode {
  .item-content {
    min-height: calc(68px * var(--playlist-item-scale, 1));
    padding: calc(var(--spacing-md) * var(--playlist-item-scale, 1)) calc(var(--spacing-lg) * var(--playlist-item-scale, 1));
  }

  .item-name {
    font-size: 1.7em;
  }

  .item-duration {
    font-size: 1.7em;
  }

  .status-pill {
    font-size: calc(15px * var(--playlist-item-scale, 1));
    height: calc(34px * var(--playlist-item-scale, 1));
    padding: calc(2px * var(--playlist-item-scale, 1)) calc(12px * var(--playlist-item-scale, 1));
  }

  .behavior-icon {
    font-size: calc(20px * var(--playlist-item-scale, 1)) !important;
  }

  /* Enlarge the remaining action buttons (preview, play/stop, set-next) for
     touch — double width vs. height so they're easier to hit without
     misjudging horizontal position. :deep() reaches into the ActionButton
     child component's root. */
  :deep(.action-btn--playlist) {
    width: calc(112px * var(--playlist-item-scale, 1));
    height: calc(56px * var(--playlist-item-scale, 1));

    .material-symbols-rounded {
      font-size: calc(28px * var(--playlist-item-scale, 1));
    }
  }

  .item-actions {
    gap: calc(var(--spacing-sm) * var(--playlist-item-scale, 1));
  }

  /* Not selectable — row is a playback surface, not a list to click into. */
  .item-content {
    cursor: default;
  }
}

/* Phone (html.is-compact, useCompactLayout): the row is the full screen
   width, so the name gets the room. Pre-listen and the behaviour flags go —
   a phone is not where cues are auditioned or inspected — and Play / Set
   next stay at 44px, the smallest comfortable thumb target. */
html.is-compact .playlist-item {
  .item-content {
    min-height: 56px;
    padding: var(--spacing-xs) var(--spacing-sm);
    font-size: 1rem;
  }
  .item-index { font-size: 1em; min-width: 1.6em; }
  .item-name { font-size: 1.05em; }
  .item-duration { font-size: 1.05em; font-variant-numeric: tabular-nums; }
  .behavior-indicators { display: none; }
  .status-pill { font-size: 12px; height: 24px; padding: 0 8px; }
  .item-actions { gap: var(--spacing-xs); }
  :deep(.action-btn--playlist) {
    width: 44px;
    height: 44px;
    .material-symbols-rounded { font-size: 22px; }
  }
  .item-actions > .action-preview { display: none; }
  .item-content { touch-action: manipulation; }
}

@media (max-width: 1050px) {
  .playlist-item.show-mode {
    .item-content {
      min-height: calc(56px * var(--playlist-item-scale, 1));
      padding: calc(var(--spacing-sm) * var(--playlist-item-scale, 1)) calc(var(--spacing-md) * var(--playlist-item-scale, 1));
    }

    .item-actions {
      gap: calc(var(--spacing-xs) * var(--playlist-item-scale, 1));
    }

    :deep(.action-btn--playlist) {
      width: calc(44px * var(--playlist-item-scale, 1));
      height: calc(44px * var(--playlist-item-scale, 1));

      .material-symbols-rounded {
        font-size: calc(22px * var(--playlist-item-scale, 1));
      }
    }
  }
}
</style>
