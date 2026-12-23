<template>
  <div ref="headerRef" class="project-header">
    <div ref="leftRef" class="header-left">
      <img
        ref="logoRef"
        :src="isDark ? './assets/icons/SVG/liveplay-icon-darkmode@web.svg' : './assets/icons/SVG/liveplay-icon-lightmode@web.svg'"
        alt="LivePlay"
        class="header-logo"
      />
      <h2
        ref="nameRef"
        class="project-name"
        :class="{ 'project-name--hidden': hideTitle }"
        :title="currentProject?.name"
      >{{ currentProject?.name || t('project.noProject') }}</h2>
      <span
        v-if="currentProject && !autoSaveEnabled && hasUnsavedChanges"
        class="unsaved-pill"
      >{{ t('project.unsavedChanges') }}</span>
    </div>

    <div
      v-if="silenceWarning"
      ref="warningRef"
      class="silence-warning"
      :class="[silenceWarningClass, { 'silence-warning--left': warningMode === 'left' }]"
      :style="warningStyle"
    >
      {{ t('project.silenceCountdown', { seconds: Math.ceil(silenceWarning) }) }}
    </div>

    <!-- `fit-N` is how far the right-hand block has had to compact itself to
         share the row with the title: labels give way to icons one group at a
         time, and only then does the project name start to truncate. See
         fitHeader() — measured, not breakpointed, because 21 locales and any
         project name make the natural width unknowable in advance. -->
    <div ref="rightRef" class="header-right" :class="`fit-${fitLevel}`">
      <!-- Appears the moment the socket drops; spins for as long as we retry. -->
      <ConnectionStatusPill />

      <!-- The panes: Playlist, Cart Player, Mixer. Always here, so a pane
           closed from its own header or dragged shut is one click away. -->
      <WorkspaceBar :icon-only="fitLevel >= 5" />

      <span class="header-divider" aria-hidden="true"></span>

      <!-- An action, so it looks like a button — not a toggle, not a switch. -->
      <Btn
        class="header-action"
        :class="{ 'header-action--icon': fitLevel >= 3 }"
        icon="settings"
        :text="t('settings.title')"
        :title="t('settings.title')"
        @click="openSettings()"
      />

      <span class="header-divider" aria-hidden="true"></span>

      <!-- Modes are switches. Autosave: on by default; when off the project is
           only saved via File > Save and an "Unsaved Changes" pill appears by
           the title. -->
      <button
        type="button"
        class="autosave-toggle"
        role="switch"
        :aria-checked="autoSaveEnabled"
        :aria-label="t('project.autosave')"
        :title="t('project.autosave')"
        :disabled="!currentProject"
        @click="setAutoSave(!autoSaveEnabled)"
      >
        <span v-if="fitLevel >= 4" class="material-symbols-rounded autosave-toggle__icon" aria-hidden="true">save</span>
        <span v-else class="autosave-toggle__label">{{ t('project.autosave') }}</span>
        <span class="autosave-toggle__track" :class="{ 'autosave-toggle__track--on': autoSaveEnabled }">
          <span class="autosave-toggle__thumb"></span>
        </span>
      </button>

      <!-- Show Mode: the touch-friendly playback layout (edit buttons hidden,
           larger touch targets). Per-device, not in the project. -->
      <button
        type="button"
        class="autosave-toggle showmode-toggle"
        role="switch"
        :aria-checked="uiMode === 'playback'"
        :aria-label="t('showMode.toggle')"
        :disabled="!currentProject"
        :title="t('showMode.toggleHint')"
        @click="toggleUiMode"
      >
        <span v-if="fitLevel >= 4" class="material-symbols-rounded autosave-toggle__icon" aria-hidden="true">theaters</span>
        <span v-else class="autosave-toggle__label">{{ t('showMode.toggle') }}</span>
        <span class="autosave-toggle__track" :class="{ 'autosave-toggle__track--on': uiMode === 'playback' }">
          <span class="autosave-toggle__thumb"></span>
        </span>
      </button>

      <span class="header-divider" aria-hidden="true"></span>

      <!-- Clock pair: wall clock always shown; LTC box only appears once an
           LTC output device is configured in Project Settings — otherwise
           it's permanent header clutter that never does anything. -->
      <div class="clock-pair">
        <div class="digital-clock clock--active">
          <span class="clock-label">{{ t('project.clock') }}</span>
          <span class="clock-value">{{ currentTime }}</span>
        </div>
        <div v-if="hasLtcOutput" class="digital-clock" :class="ltcTimecode ? 'clock--active' : 'clock--inactive'">
          <span class="clock-label">LTC</span>
          <span class="clock-value">{{ ltcTimecode ?? '--:--:--:--' }}</span>
        </div>
      </div>
    </div>
  </div>

</template>

<script setup lang="ts">
import Btn from './Btn.vue';
import WorkspaceBar from './WorkspaceBar.vue';
import type { AudioItem } from '~/types/project';

const { currentProject, findItemByUuid, findItemByIndex, autoSaveEnabled, hasUnsavedChanges, setAutoSave } = useProject();
const { t } = useLocalization();
const { activeCues } = useAudioEngine();
const { uiMode, toggleUiMode } = useUiMode();

// Settings is a full-window page mounted at app level, not a modal owned by
// this header — the button only opens it. It is deep-linkable, so the section
// is part of the URL rather than a flag here.
const { open: openSettings } = useSettingsPage();
const { currentLocale } = useLocalization();
const server = useLiveplayServer();

// The operator's own theme (U4), not the open document's. The RESOLVED mode,
// because the preference can say "system" and a logo cannot be drawn in that.
const isDark = computed(() => usePreferences().resolvedThemeMode.value === 'dark');
const currentTime = ref('00:00:00');

// ---- Silence warning -------------------------------------------------------

const silenceWarning = ref<number | null>(null);

const silenceWarningClass = computed(() => {
  if (!silenceWarning.value) return '';
  const seconds = silenceWarning.value;
  if (seconds <= 5) return 'flash-fast';
  if (seconds <= 10) return 'flash-medium';
  if (seconds <= 30) return 'flash-slow';
  return 'warning-yellow';
});

// ---- Silence-warning placement --------------------------------------------
// The warning sits centred over the header, but the header's right side now
// carries buttons + clocks. We adapt:
//   1. center : enough room → keep it centred over the whole header.
//   2. gap    : centred banner would overlap the left/right blocks → centre it
//               in the free gap between the title area and the buttons/clocks.
//   3. left   : it still won't fit in the gap → align it left and let it take
//               the project title's place (the logo stays put).
const headerRef  = ref<HTMLElement | null>(null);
const leftRef    = ref<HTMLElement | null>(null);
const logoRef    = ref<HTMLElement | null>(null);
const rightRef   = ref<HTMLElement | null>(null);
const warningRef = ref<HTMLElement | null>(null);

const warningMode = ref<'center' | 'gap' | 'left'>('center');
const warningLeftPx = ref(0);
const hideTitle = computed(() => !!silenceWarning.value && warningMode.value === 'left');

const warningStyle = computed(() => ({
  left: `${warningLeftPx.value}px`,
  transform: warningMode.value === 'left' ? 'translateX(0)' : 'translateX(-50%)',
}));

const PLACEMENT_MARGIN = 12; // breathing room kept from neighbouring blocks

function recomputeWarningPlacement() {
  const header = headerRef.value;
  const warning = warningRef.value;
  const left = leftRef.value;
  const logo = logoRef.value;
  const right = rightRef.value;
  if (!header || !warning || !left || !logo || !right) return;

  const headerRect = header.getBoundingClientRect();
  // Geometry is measured with the title always occupying space, so the chosen
  // mode never oscillates: in "left" mode the title is only made invisible, it
  // keeps its layout box.
  //
  // The left block stretches (so the title can truncate), which puts its own
  // right edge against the buttons whatever the title's length. The edge that
  // matters is where its CONTENT stops.
  const leftEdge = Math.max(
    ...Array.from(left.children).map(c => c.getBoundingClientRect().right),
  ) - headerRect.left;
  const rightEdge = right.getBoundingClientRect().left - headerRect.left;
  const logoEdge  = logo.getBoundingClientRect().right - headerRect.left;
  const w = warning.offsetWidth;
  const center = headerRect.width / 2;

  // 1. Centred over the whole header without touching either block?
  if (center - w / 2 >= leftEdge + PLACEMENT_MARGIN &&
      center + w / 2 <= rightEdge - PLACEMENT_MARGIN) {
    warningMode.value = 'center';
    warningLeftPx.value = center;
    return;
  }

  // 2. Centred within the free gap between the two blocks?
  const gapAvail = (rightEdge - leftEdge) - 2 * PLACEMENT_MARGIN;
  if (w <= gapAvail) {
    warningMode.value = 'gap';
    warningLeftPx.value = (leftEdge + rightEdge) / 2;
    return;
  }

  // 3. Fall back to left-aligned, taking the title's place (logo stays).
  warningMode.value = 'left';
  warningLeftPx.value = logoEdge + PLACEMENT_MARGIN;
}

// ---- Fitting the row -------------------------------------------------------
// Everything here has to share one row at any window width, in any of the
// locales, beside any project name. The right-hand block compacts in steps,
// each giving up the least useful text first. The show's name outranks every
// label here, so up to TITLE_KEEP_PX of it is protected until every step is
// spent; past that, a long name truncates rather than costing a label.
//
//   0  everything labelled
//   1  the clocks drop their captions and shrink
//   2  tighter spacing, no dividers
//   3  Settings becomes an icon button (a gear needs no caption)
//   4  the mode switches swap their labels for icons
//   5  pane toggles lose their labels (the icons + tooltips still say which)
//
// The labels go last on purpose: they are what tells a newcomer what each
// control is, so the spacing and the clocks give way first.
//
// Measured rather than breakpointed: German labels, a long show name or the
// LTC clock appearing all move the point at which each step is needed.
const FIT_MAX = 5;
const TITLE_KEEP_PX = 200;
const fitLevel = ref(0);
const nameRef = ref<HTMLElement | null>(null);
let fitting = false;

function headerFits(): boolean {
  const header = headerRef.value, left = leftRef.value, right = rightRef.value, name = nameRef.value;
  if (!header || !left || !right || !name) return true;
  const cs = getComputedStyle(header);
  const inner = header.clientWidth - parseFloat(cs.paddingLeft) - parseFloat(cs.paddingRight);
  const gap = parseFloat(cs.columnGap) || 16;
  // The left block (.header-left) has flex: 1 1 auto, so its bounding client rect
  // stretches across all remaining horizontal space in the row. To test whether
  // a given fitLevel fits, we must measure the ACTUAL intrinsic width needed by
  // the left block's visible children plus the title's protected width, NOT
  // left.getBoundingClientRect().width (which would falsely report that the left
  // block takes all leftover space and prevent the header from ever expanding back).
  let leftNeed = 0;
  let visibleCount = 0;
  for (const child of Array.from(left.children) as HTMLElement[]) {
    if (child.offsetWidth === 0 && child.offsetHeight === 0) continue;
    visibleCount++;
    if (child === name) {
      leftNeed += Math.min(name.scrollWidth, TITLE_KEEP_PX);
    } else {
      leftNeed += child.getBoundingClientRect().width;
    }
  }
  const leftCs = getComputedStyle(left);
  const leftGap = parseFloat(leftCs.gap) || 16;
  if (visibleCount > 1) {
    leftNeed += leftGap * (visibleCount - 1);
  }

  return right.getBoundingClientRect().width <= inner - leftNeed - gap;
}

async function fitHeader() {
  if (fitting) return;
  fitting = true;
  try {
    // From the top every time: a wider window may now afford a lower step.
    // Every iteration is a microtask, so no intermediate step is ever painted.
    for (let level = 0; level <= FIT_MAX; level++) {
      fitLevel.value = level;
      await nextTick();
      if (headerFits()) break;
    }
  } finally {
    fitting = false;
  }
  recomputeWarningPlacement();
}

// Recompute whenever the displayed text changes (digit count shifts width) or
// the header is resized.
watch(() => [silenceWarning.value, isDark.value], () => {
  nextTick(recomputeWarningPlacement);
});

const checkForSilence = () => {
  // The user can opt out of the silence warning entirely in project settings.
  if (!currentProject.value
      || activeCues.value.size === 0
      || (currentProject.value as any).settings?.disableSilenceWarning) {
    silenceWarning.value = null;
    return;
  }

  const cueEndTimes = new Map<string, { time: number; hasValidBehavior: boolean }>();

  for (const [uuid, cue] of activeCues.value) {
    const item = findItemByUuid(uuid);
    if (!item || item.type !== 'audio') continue;
    const audioItem = item as any;
    const timeRemaining = cue.duration - cue.currentTime;
    const hasValidEndBehavior = validateEndBehavior(audioItem);
    cueEndTimes.set(uuid, { time: timeRemaining, hasValidBehavior: hasValidEndBehavior });
  }

  if (cueEndTimes.size === 1) {
    const [, { time, hasValidBehavior }] = Array.from(cueEndTimes.entries())[0];
    silenceWarning.value = (!hasValidBehavior && time <= 60) ? time : null;
    return;
  }

  let minTimeToActualSilence = Infinity;
  const sortedCues = Array.from(cueEndTimes.entries()).sort((a, b) => a[1].time - b[1].time);

  for (let i = 0; i < sortedCues.length; i++) {
    const [, { time, hasValidBehavior }] = sortedCues[i];
    let cuesStillPlaying = 0;
    for (let j = 0; j < sortedCues.length; j++) {
      if (i === j) continue;
      if (sortedCues[j][1].time > time) cuesStillPlaying++;
    }
    if (cuesStillPlaying === 0 && !hasValidBehavior) {
      minTimeToActualSilence = Math.min(minTimeToActualSilence, time);
      break;
    }
  }

  silenceWarning.value = (minTimeToActualSilence <= 60 && minTimeToActualSilence !== Infinity)
    ? minTimeToActualSilence
    : null;
};

const validateEndBehavior = (audioItem: any): boolean => {
  if (!audioItem.endBehavior || audioItem.endBehavior.action === 'nothing') return false;
  const action = audioItem.endBehavior.action;
  if (action === 'next' || action === 'play-next') {
    const currentIndex = audioItem.index;
    if (!currentIndex || !currentProject.value) return false;
    const parentIndex = currentIndex.slice(0, -1);
    const currentPosition = currentIndex[currentIndex.length - 1];
    if (parentIndex.length === 0) {
      return !!currentProject.value.items[currentPosition + 1];
    } else {
      const parent = findItemByIndex(parentIndex);
      return !!(parent && parent.type === 'group' && (parent as any).children[currentPosition + 1]);
    }
  }
  if (action === 'goto-item') {
    return !!(audioItem.endBehavior.targetUuid && findItemByUuid(audioItem.endBehavior.targetUuid));
  }
  if (action === 'goto-index') {
    const ti = audioItem.endBehavior.targetIndex;
    return !!(ti && Array.isArray(ti) && findItemByIndex(ti));
  }
  if (action === 'loop') return true;
  return false;
};

// ---- Wall clock ------------------------------------------------------------

const updateClock = () => {
  const now = new Date();
  currentTime.value = [
    now.getHours(),
    now.getMinutes(),
    now.getSeconds(),
  ].map(n => String(n).padStart(2, '0')).join(':');
};

// ---- LTC timecode ----------------------------------------------------------

// Frame-rate lookup: index matches the ltcFrameRateIndex values in project.ts
const FPS_TABLE = [24, 25, 29.97, 29.97, 30] as const;

function parseTcToFrames(tc: string, fps: number): number {
  const parts = tc.replace(';', ':').split(':');
  if (parts.length !== 4) return 0;
  const [h, m, s, f] = parts.map(Number);
  return ((h * 3600 + m * 60 + s) * Math.round(fps)) + f;
}

function framesToTc(totalFrames: number, fps: number): string {
  const fpsInt = Math.round(fps);
  const f = totalFrames % fpsInt;
  const totalSecs = Math.floor(totalFrames / fpsInt);
  const s = totalSecs % 60;
  const m = Math.floor(totalSecs / 60) % 60;
  const h = Math.floor(totalSecs / 3600);
  return [h, m, s, f].map(n => String(n).padStart(2, '0')).join(':');
}

// Whether the project names an LTC output at all — the LTC clock box is only
// rendered when this is true, so it doesn't sit in the (increasingly crowded)
// header as permanent dead weight for projects that never use timecode.
const hasLtcOutput = computed(() => !!(currentProject.value as any)?.settings?.ltcOutput);

// Returns the current LTC timecode string if any active cue is outputting LTC
// to a configured LTC output, otherwise null (→ box shown grey with dashes).
const ltcTimecode = computed<string | null>(() => {
  const ltcOutput = (currentProject.value as any)?.settings?.ltcOutput;
  if (!ltcOutput) return null;

  for (const [uuid, cue] of activeCues.value) {
    const item = findItemByUuid(uuid);
    if (!item || item.type !== 'audio') continue;
    const ai = item as AudioItem & { ltcEnabled?: boolean; ltcFrameRateIndex?: number; ltcStartTimecode?: string };
    if (!ai.ltcEnabled) continue;

    const fps = FPS_TABLE[ai.ltcFrameRateIndex ?? 4] ?? 30;
    const startTc = ai.ltcStartTimecode ?? '00:00:00:00';
    const startFrames = parseTcToFrames(startTc, fps);
    const elapsedFrames = Math.floor(cue.currentTime * fps);
    return framesToTc(startFrames + elapsedFrames, fps);
  }
  return null;
});

// Content that changes the header's natural width without resizing it. Down
// here because the getter runs at once, and hasLtcOutput is declared above.
watch(
  // The labels themselves, not just the locale code: the code is set before
  // the translation files have arrived, so the first labels measured can be
  // raw keys that are far wider than the words that replace them.
  () => [currentProject.value?.name, currentLocale.value, hasLtcOutput.value,
         autoSaveEnabled.value, hasUnsavedChanges.value, server.connected,
         t('playlist.title'), t('cart.title'), t('mixer.title'), t('settings.title'),
         t('project.autosave'), t('showMode.toggle')],
  () => { void fitHeader(); },
);

onMounted(() => {
  updateClock();
  const clockInterval = setInterval(updateClock, 1000);
  const silenceInterval = setInterval(checkForSilence, 100);

  // Re-fit (which re-places the silence banner too) whenever the header's
  // geometry changes, AND whenever what is in it changes size by itself.
  // Watching the header alone missed the cases that matter at startup: the
  // "Reconnecting…" pill still fading out, the icon font or the translations
  // arriving a moment after mount. Each of those left the row measured too
  // wide and stuck on icons with nothing to prompt a second look. The right
  // block's own size changes whenever fitHeader moves a step, too, but that
  // settles after one pass: the second pass lands on the same step and the
  // same size, so the observer has nothing new to report.
  let resizeObserver: ResizeObserver | null = null;
  const onResize = () => { void fitHeader(); };
  if (headerRef.value && typeof ResizeObserver !== 'undefined') {
    resizeObserver = new ResizeObserver(onResize);
    resizeObserver.observe(headerRef.value);
    if (nameRef.value) resizeObserver.observe(nameRef.value);
  }
  window.addEventListener('resize', onResize);
  void fitHeader();
  const refitOnFonts = () => { void fitHeader(); };
  document.fonts?.ready.then(refitOnFonts).catch(() => {});
  document.fonts?.addEventListener?.('loadingdone', refitOnFonts);

  onUnmounted(() => {
    clearInterval(clockInterval);
    clearInterval(silenceInterval);
    if (resizeObserver) resizeObserver.disconnect();
    window.removeEventListener('resize', onResize);
    document.fonts?.removeEventListener?.('loadingdone', refitOnFonts);
  });
});
</script>

<style scoped lang="scss">
// Phone (useCompactLayout): the bottom tab bar switches panes, so the header
// keeps only what a remote needs — logo, name, Settings, Show Mode, clock —
// and stays clear of the notch.
html.is-compact {
  .project-header {
    min-height: 48px;
    padding: calc(env(safe-area-inset-top) + 4px) max(var(--spacing-md), env(safe-area-inset-right))
             4px max(var(--spacing-md), env(safe-area-inset-left));
    column-gap: var(--spacing-sm);
  }
  .header-logo { width: 28px; height: 28px; }
  .project-name { font-size: 15px; }
  .header-right { gap: var(--spacing-sm); }
  .header-right > .ws-bar,
  .header-divider,
  .autosave-toggle:not(.showmode-toggle) { display: none; }
  .digital-clock { padding: 2px var(--spacing-sm); }
  .clock-label { display: none; }
  .clock-value { font-size: 15px; }
}

.project-header {
  position: relative;
  display: flex;
  align-items: center;
  justify-content: space-between;
  padding: var(--spacing-sm) var(--spacing-lg);
  background-color: var(--color-surface);
  border-bottom: 1px solid var(--color-border);
  min-height: 60px;
}

.project-header {
  column-gap: var(--spacing-md);
}

/* Stretches so the title can give way; fitHeader() protects up to
   TITLE_KEEP_PX of it by compacting the right-hand block first. */
.header-left {
  display: flex;
  align-items: center;
  gap: var(--spacing-md);
  flex: 1 1 auto;
  min-width: 0;
}

.header-logo {
  width: 36px;
  height: 36px;
  object-fit: contain;
  flex-shrink: 0;
}

.project-name {
  font-size: 18px;
  font-weight: 600;
  color: var(--color-text-primary);
  margin: 0;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.header-right {
  display: flex;
  align-items: center;
  gap: var(--spacing-md);
  flex: 0 0 auto;
}

.header-divider {
  width: 1px;
  align-self: stretch;
  margin: 6px 0;
  background-color: var(--color-border);
  flex-shrink: 0;
}

/* Settings as an icon button (fit step 2). Btn renders icon + text spans; the
   title attribute keeps the name on hover. */
.header-action--icon {
  padding-left: var(--spacing-sm);
  padding-right: var(--spacing-sm);

  :deep(span:not(.material-symbols-rounded)) { display: none; }
}

.autosave-toggle__icon {
  font-size: 20px;
}

/* Fit step 1 onwards: the clocks lose their captions and shrink. */
.header-right:not(.fit-0) {
  .clock-label { display: none; }
  .digital-clock {
    min-width: 0;
    padding: 4px var(--spacing-sm);
  }
  .clock-value { font-size: 17px; }
}

/* Fit step 2 onwards: every pixel of spacing back. */
.header-right:not(.fit-0):not(.fit-1) {
  gap: var(--spacing-sm);
  .header-divider { display: none; }
}

/* "Unsaved Changes" pill — styled like the playback status pills (yellow
   warning, black text), shown next to the project title when autosave is off
   and edits are pending. */
.unsaved-pill {
  display: inline-flex;
  align-items: center;
  padding: 2px 8px;
  border-radius: 2px;
  font-size: 14px;
  font-weight: 600;
  white-space: nowrap;
  flex-shrink: 0;
  background-color: var(--color-warning);
  color: black;
}

/* Autosave toggle switch */
.autosave-toggle {
  display: inline-flex;
  align-items: center;
  gap: var(--spacing-sm);
  background: none;
  border: none;
  padding: 0;
  cursor: pointer;
  color: var(--color-text-secondary);
  font-family: inherit;

  &:disabled {
    opacity: 0.4;
    cursor: default;
  }
}

.autosave-toggle__label {
  font-size: 13px;
  font-weight: 600;
  white-space: nowrap;
}

.autosave-toggle__track {
  position: relative;
  width: 36px;
  height: 20px;
  border-radius: 10px;
  background-color: var(--color-border);
  transition: background-color var(--transition-base);
  flex-shrink: 0;
}

.autosave-toggle__track--on {
  background-color: var(--color-accent);
}

.autosave-toggle__thumb {
  position: absolute;
  top: 2px;
  left: 2px;
  width: 16px;
  height: 16px;
  border-radius: 50%;
  background-color: #fff;
  transition: transform var(--transition-base);
}

.autosave-toggle__track--on .autosave-toggle__thumb {
  transform: translateX(16px);
}

/* Two clocks side-by-side, never re-arrange */
.clock-pair {
  display: flex;
  gap: var(--spacing-sm);
  align-items: stretch;
}

.digital-clock {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  padding: 4px var(--spacing-md);
  border: 2px solid currentColor;
  border-radius: var(--border-radius-md);
  background-color: var(--color-surface);
  transition: color var(--transition-base), border-color var(--transition-base);
  min-width: 110px;
}

.clock--active {
  color: var(--color-accent);
}

.clock--inactive {
  color: var(--color-text-secondary);
  opacity: 0.5;
}

.clock-label {
  font-family: var(--font-mono);
  font-size: 9px;
  font-weight: 700;
  letter-spacing: 0.12em;
  text-transform: uppercase;
  line-height: 1;
  margin-bottom: 2px;
}

.clock-value {
  font-family: var(--font-mono);
  font-size: 22px;
  font-weight: 700;
  letter-spacing: 0.05em;
  line-height: 1;
}

.silence-warning {
  position: absolute;
  /* left + transform are set inline (adaptive placement, see script).
     Vertical centring comes from the flex container's static position. */
  padding: var(--spacing-xs) var(--spacing-lg);
  border-radius: var(--border-radius-md);
  font-weight: 700;
  font-size: 16px;
  color: #000;
  white-space: nowrap;
  box-shadow: 0 2px 8px rgba(0, 0, 0, 0.2);
  z-index: 10;
}

/* Left-aligned fallback sits in the title's place — tighten the horizontal
   padding so it reads like a header label rather than a centred banner. */
.silence-warning--left {
  padding-left: var(--spacing-md);
  padding-right: var(--spacing-md);
}

/* In the left-aligned fallback the project title is hidden but keeps its
   layout box, so placement geometry stays stable (no flip-flopping). */
.project-name--hidden {
  visibility: hidden;
}

.silence-warning.warning-yellow  { background-color: #fbbf24; }
.silence-warning.flash-slow      { background-color: #fbbf24; animation: flash-slow   2s   ease-in-out infinite; }
.silence-warning.flash-medium    { background-color: #f56d1f; animation: flash-medium 1s   ease-in-out infinite; }
.silence-warning.flash-fast      { background-color: #dc2626; color: #fff; animation: flash-fast 0.5s ease-in-out infinite; }

@keyframes flash-slow   { 0%, 100% { opacity: 0; } 50% { opacity: 1; } }
@keyframes flash-medium { 0%, 100% { opacity: 0; } 50% { opacity: 1; } }
@keyframes flash-fast   { 0%, 100% { opacity: 0; } 50% { opacity: 1; } }
</style>
