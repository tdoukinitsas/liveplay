<template>
  <!--
    A live fader on the Remote raster: a channel's or a bus's level on the
    desk, with its mute. Vertical in a tile taller than wide, horizontal
    otherwise, so it suits a row of channel strips as well as one long master
    slider across a phone.

    The thumb moves RELATIVE to where the finger lands, never jumping to it: a
    thumb brushing the track on a phone in the dark must not slam a channel
    to +10 dB. Straying sideways from the fader while dragging makes it finer
    (scrubbing, as on a phone's audio player). While a hand is on it, values coming back from the desk are
    ignored; after that, until the server has the last move (useRemote).

    A fader whose level the desk hasn't told yet is locked: moved from the
    bottom, where it would be drawn, it would pull the channel down with it.
    Its mute still works.
  -->
  <div
    class="rl"
    :class="{
      'rl--horizontal': horizontal,
      'rl--muted': muted === true,
      'rl--blocked': !!blocked,
      'rl--waiting': waiting,
      'rl--dragging': dragging,
      'rl--fine': !!scrub,
      'rl--editing': editing,
    }"
    :style="tileStyle"
    :title="blocked || (waiting ? t('remote.levelWaiting') : undefined)"
  >
    <div class="rl-head">
      <span class="rl-label">{{ control.label || schema?.label || t('remote.fader') }}</span>
      <span class="rl-value" aria-hidden="true">{{ formatDb(shownDb, min) }}<small v-if="shownDb !== undefined && (scrub || unit)"> {{ scrub || unit }}</small></span>
    </div>

    <div
      ref="trackEl"
      class="rl-track"
      role="slider"
      :tabindex="editing || blocked || waiting ? -1 : 0"
      :aria-label="control.label || schema?.label || t('remote.fader')"
      :aria-valuemin="min"
      :aria-valuemax="limit"
      :aria-valuenow="shownDb ?? undefined"
      :aria-valuetext="shownDb === undefined ? t('remote.levelUnknown') : `${formatDb(shownDb, min)} ${unit}`"
      :aria-orientation="horizontal ? 'horizontal' : 'vertical'"
      :aria-disabled="blocked || editing || waiting ? 'true' : undefined"
      @pointerdown="onPointerDown"
      @keydown="onKey"
    >
      <div class="rl-rail">
        <div class="rl-fill" :style="fillStyle"></div>
        <div class="rl-zero" :style="zeroStyle" aria-hidden="true"></div>
      </div>
      <div v-if="shownDb !== undefined" class="rl-thumb" :style="thumbStyle" aria-hidden="true"></div>
    </div>

    <div class="rl-foot">
      <span v-if="offlineWhy" class="rl-offline" :title="offlineWhy">
        <span class="material-symbols-rounded" aria-hidden="true">wifi_off</span>
      </span>
      <span v-else-if="failure" class="rl-offline" :title="failure">
        <span class="material-symbols-rounded" aria-hidden="true">error</span>
      </span>
      <span v-else-if="waiting" class="rl-offline" :title="t('remote.levelWaiting')">
        <span class="material-symbols-rounded" aria-hidden="true">lock</span>
      </span>
      <button
        v-if="hasMute"
        type="button"
        class="rl-mute"
        :class="{ 'rl-mute--on': muted === true }"
        :aria-pressed="muted === true"
        :disabled="editing || !!blocked"
        :title="muted ? t('remote.unmute') : t('remote.mute')"
        @click="toggleMute"
      >{{ t('remote.muteShort') }}</button>
    </div>
  </div>
</template>

<script setup lang="ts">
import type { RemoteControl } from '~/types/remote';
import { dbToTravel, formatDb, travelToDb } from '~/utils/remoteGrid';
import { scrubRate } from '~/utils/scrubRate';

const props = defineProps<{
  control: RemoteControl;
  /** The layout is being arranged: the fader is a picture, not a control. */
  editing?: boolean;
  /** Why it can't be used now ('' = it can). */
  blocked?: string;
  /** Tile size in cells, to pick the orientation. */
  cellAspect?: number;
}>();

const { t } = useLocalization();
const { levels, offline, failed, levelSchemaOf, levelMaxOf, setLevel, flushLevels } = useRemote();

const schema = computed(() => levelSchemaOf(props.control));
const min = computed(() => schema.value?.min ?? -90);
const max = computed(() => schema.value?.max ?? 10);
// The scale stays the desk's; the hand stops at the connection's limit.
const limit = computed(() => levelMaxOf(props.control));
const unit = computed(() => schema.value?.unit ?? 'dB');
const horizontal = computed(() => (props.cellAspect ?? props.control.w / props.control.h) > 1.2);

const hasMute = computed(() => {
  const m = schema.value?.mute;
  if (typeof m === 'string') return !!String(props.control.options?.[m] ?? '').trim();
  return m === true;
});

const live = computed(() => levels.value[props.control.id]);
const muted = computed(() => live.value?.muted);
const offlineWhy = computed(() => (props.control.connectionId ? offline.value[props.control.connectionId] : '') || '');
const failure = computed(() => {
  const f = failed.value[props.control.id];
  return f && Date.now() - f.at < 5000 ? f.error : '';
});

// ---- The value shown ---------------------------------------------------
// While dragging the hand's value, otherwise the desk's.
const localDb = ref<number | undefined>(undefined);
const dragging = ref(false);
/** "½×" and finer while the finger is off to the side, else ''. */
const scrub = ref('');

const shownDb = computed(() => (dragging.value ? localDb.value : live.value?.db));

/** The device can report this level and hasn't yet. One that never reports
 *  (no feedback, as OSC) stays usable: there is nothing to wait for. */
const waiting = computed(() => !props.editing && !props.blocked && schema.value?.feedback === true && shownDb.value === undefined);

const travel = computed(() => (shownDb.value === undefined ? 0 : dbToTravel(shownDb.value, min.value, max.value)));
const zeroTravel = computed(() => (min.value < 0 && max.value > 0 ? dbToTravel(0, min.value, max.value) : -1));

const pct = (v: number) => `${(v * 100).toFixed(2)}%`;
const fillStyle = computed(() => (horizontal.value
  ? { width: pct(travel.value) }
  : { height: pct(travel.value) }));
const thumbStyle = computed(() => (horizontal.value
  ? { left: pct(travel.value) }
  : { bottom: pct(travel.value) }));
const zeroStyle = computed(() => (zeroTravel.value < 0 ? { display: 'none' } : horizontal.value
  ? { left: pct(zeroTravel.value) }
  : { bottom: pct(zeroTravel.value) }));
const tileStyle = computed(() => (props.control.color ? { '--rl-color': props.control.color } : undefined));

function send(db: number) {
  const v = Math.min(limit.value, Math.max(min.value, Math.round(db * 10) / 10));
  if (v === localDb.value && dragging.value) return;
  localDb.value = v;
  setLevel(props.control.id, { db: v });
}

// ---- Pointer -----------------------------------------------------------
const trackEl = ref<HTMLElement | null>(null);

function onPointerDown(e: PointerEvent) {
  if (props.editing || props.blocked || waiting.value || e.button > 0) return;
  const el = trackEl.value;
  if (!el) return;
  e.preventDefault();
  el.focus({ preventScroll: true });
  try { el.setPointerCapture(e.pointerId); } catch { /* best effort */ }
  const rect = el.getBoundingClientRect();
  const length = Math.max(1, horizontal.value ? rect.width : rect.height);
  const sideways = horizontal.value;
  const startCross = sideways ? e.clientY : e.clientX;
  let lastPos = sideways ? e.clientX : e.clientY;
  // A device that never reports its level starts where it is drawn: at the bottom.
  let at = travel.value;
  localDb.value = shownDb.value ?? min.value;
  dragging.value = true;
  // Step by step, so a change of rate never moves the fader by itself.
  // Shift: a tenth of the rate, wherever the pointer is.
  const onMove = (ev: PointerEvent) => {
    if (ev.pointerId !== e.pointerId) return;
    const pos = sideways ? ev.clientX : ev.clientY;
    const { rate, label } = scrubRate((sideways ? ev.clientY : ev.clientX) - startCross);
    scrub.value = label;
    at += ((sideways ? pos - lastPos : lastPos - pos) / length) * (ev.shiftKey ? 0.1 : rate);
    lastPos = pos;
    send(travelToDb(at, min.value, max.value));
  };
  const end = (ev: PointerEvent) => {
    if (ev.pointerId !== e.pointerId) return;
    dragging.value = false;
    scrub.value = '';
    flushLevels();
    el.removeEventListener('pointermove', onMove);
    el.removeEventListener('pointerup', end);
    el.removeEventListener('pointercancel', end);
    try { el.releasePointerCapture(e.pointerId); } catch { /* released */ }
  };
  el.addEventListener('pointermove', onMove);
  el.addEventListener('pointerup', end);
  el.addEventListener('pointercancel', end);
}

// ---- Keyboard ----------------------------------------------------------
function onKey(e: KeyboardEvent) {
  if (props.editing || props.blocked) return;
  if (waiting.value && e.key.toLowerCase() !== 'm') return;
  const step = e.shiftKey ? 3 : 0.5;
  const now = shownDb.value ?? min.value;
  let next: number | null = null;
  switch (e.key) {
    case 'ArrowUp': case 'ArrowRight': next = now + step; break;
    case 'ArrowDown': case 'ArrowLeft': next = now - step; break;
    case 'PageUp': next = now + 6; break;
    case 'PageDown': next = now - 6; break;
    // Home is the bottom; there is deliberately no key for the top.
    case 'Home': next = min.value; break;
    case 'm': case 'M': if (hasMute.value) { e.preventDefault(); toggleMute(); } return;
    default: return;
  }
  e.preventDefault();
  send(next);
}

function toggleMute() {
  if (props.editing || props.blocked) return;
  setLevel(props.control.id, { muted: !(muted.value === true) });
}

</script>

<style scoped lang="scss">
.rl {
  --rl-color: var(--color-accent);
  position: relative;
  display: flex;
  flex-direction: column;
  gap: 6px;
  width: 100%;
  height: 100%;
  padding: 8px;
  box-sizing: border-box;
  border-radius: var(--border-radius-lg);
  background: var(--color-surface);
  border: 1px solid var(--color-border);
  overflow: hidden;
  user-select: none;
  -webkit-user-select: none;
}

// Stacked on a vertical fader, whose tile is often one column wide; side by
// side on a horizontal one, which has the room.
.rl-head {
  display: flex;
  flex-direction: column;
  align-items: center;
  gap: 2px;
  min-width: 0;
  text-align: center;
}

.rl--horizontal .rl-head {
  flex-direction: row;
  align-items: baseline;
  justify-content: space-between;
  gap: 6px;
  text-align: left;
}

.rl-label {
  max-width: 100%;
  font-weight: 600;
  font-size: 13px;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
  min-width: 0;
}

.rl-value {
  font-variant-numeric: tabular-nums;
  font-size: 12px;
  color: var(--color-text-secondary);
  white-space: nowrap;

  small { font-size: 10px; }
}

// The track is the whole touch target, not just the thin rail drawn in it.
.rl-track {
  position: relative;
  flex: 1 1 auto;
  min-height: 40px;
  display: flex;
  justify-content: center;
  align-items: stretch;
  touch-action: none;
  cursor: ns-resize;
  border-radius: var(--border-radius-md);
  outline: none;

  &:focus-visible { box-shadow: 0 0 0 2px var(--color-accent); }
}

.rl-rail {
  position: relative;
  width: 10px;
  border-radius: 5px;
  background: color-mix(in srgb, var(--color-text-secondary) 22%, transparent);
  overflow: hidden;
}

.rl-fill {
  position: absolute;
  left: 0;
  right: 0;
  bottom: 0;
  background: var(--rl-color);
  opacity: 0.85;
}

.rl-zero {
  position: absolute;
  left: -2px;
  right: -2px;
  height: 2px;
  margin-bottom: -1px;
  background: var(--color-text-primary);
  opacity: 0.6;
}

.rl-thumb {
  position: absolute;
  left: 50%;
  width: min(72%, 64px);
  height: 22px;
  transform: translate(-50%, 50%);
  border-radius: 4px;
  background: linear-gradient(180deg, #f4f4f4 0%, #cfcfcf 45%, #8a8a8a 50%, #cfcfcf 55%, #e6e6e6 100%);
  box-shadow: 0 1px 3px rgba(0, 0, 0, 0.5);
  pointer-events: none;
}

.rl-foot {
  display: flex;
  align-items: center;
  justify-content: flex-end;
  gap: 6px;
  min-height: 0;

  &:empty { display: none; }
}

.rl-offline {
  margin-right: auto;
  color: var(--color-warning);
  display: inline-flex;

  .material-symbols-rounded { font-size: 18px; }
}

.rl-mute {
  min-width: 44px;
  min-height: 32px;
  padding: 0 10px;
  border-radius: var(--border-radius-md);
  border: 1px solid var(--color-border);
  background: var(--color-background);
  color: var(--color-text-secondary);
  font: inherit;
  font-weight: 700;
  font-size: 12px;
  letter-spacing: 0.04em;
  cursor: pointer;

  &--on {
    background: var(--color-danger);
    border-color: var(--color-danger);
    color: #fff;
  }

  &:disabled { cursor: default; opacity: 0.6; }
}

// ---- Horizontal ---------------------------------------------------------
.rl--horizontal {
  .rl-track {
    flex-direction: column;
    justify-content: center;
    cursor: ew-resize;
    min-height: 32px;
  }

  .rl-rail {
    width: auto;
    height: 10px;
  }

  .rl-fill {
    top: 0;
    right: auto;
    bottom: 0;
  }

  .rl-zero {
    top: -2px;
    bottom: -2px;
    left: auto;
    right: auto;
    width: 2px;
    height: auto;
    margin: 0 0 0 -1px;
  }

  .rl-thumb {
    top: 50%;
    left: 0;
    width: 22px;
    height: min(72%, 40px);
    transform: translate(-50%, -50%);
    background: linear-gradient(90deg, #e6e6e6 0%, #cfcfcf 45%, #8a8a8a 50%, #cfcfcf 55%, #f4f4f4 100%);
  }
}

.rl--fine .rl-thumb { outline: 2px solid var(--color-accent); outline-offset: 1px; }
.rl--fine .rl-value small { color: var(--color-accent); font-weight: 700; }
.rl--muted .rl-fill { background: var(--color-text-secondary); opacity: 0.45; }
.rl--blocked { opacity: 0.55; }
.rl--waiting .rl-track { cursor: not-allowed; opacity: 0.45; }
.rl--editing .rl-track { cursor: inherit; }
</style>
