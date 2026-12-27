<template>
  <!--
    The phone mixer's fader: horizontal, the full width of the screen, with
    the bus's level metered inside the track. A portrait phone's long side is
    its width, so this gives ~300 px of travel where a vertical strip had 70.

    Touch is relative and has to be meant: the list scrolls vertically, so a
    finger that moves up or down first belongs to the list, and only a
    sideways move takes the fader. The level moves by how far the finger
    travels, never to where it landed. Once it has the fader, moving up or
    down away from it makes it finer (scrubbing, utils/scrubRate.ts).
  -->
  <div
    ref="host"
    class="pf"
    :class="{ 'pf--active': dragging }"
    role="slider"
    tabindex="0"
    :aria-label="label"
    :aria-valuemin="minDb"
    :aria-valuemax="maxDb"
    :aria-valuenow="db"
    :aria-valuetext="formatGain(db, minDb) + ' dB'"
    @pointerdown="onDown"
    @pointermove="onMove"
    @touchmove="onTouchMove"
    @pointerup="onUp"
    @pointercancel="onCancel"
    @keydown="onKey"
    @dblclick="$emit('reset')"
  >
    <div class="pf__track">
      <div class="pf__fill" :style="{ width: pos * 100 + '%' }"></div>
      <div v-for="m in marks" :key="m.db" class="pf__mark" :class="{ 'pf__mark--unity': m.db === 0 }"
           :style="{ left: m.pct + '%' }">
        <span>{{ m.label }}</span>
      </div>
      <!-- The bus's own meter, L over R, in the same dB-to-position law as
           the fader, so a signal at 0 dBFS lines up with the 0 mark. -->
      <div v-if="mixerId" class="pf__meters" :style="{ width: meterPct + '%' }">
        <div class="pf__meter"><span :style="{ width: 100 - levelPct(left.peak.value) + '%' }"></span></div>
        <div class="pf__meter"><span :style="{ width: 100 - levelPct(right.peak.value) + '%' }"></span></div>
      </div>
    </div>
    <span v-if="scrub" class="pf__scrub" :class="{ 'pf__scrub--left': pos > 0.5 }" aria-hidden="true">{{ scrub }}</span>
    <div class="pf__thumb" :style="{ left: `calc(${pos} * (100% - 32px))` }"><span></span></div>
  </div>
</template>

<script setup lang="ts">
import { computed, ref } from 'vue';
import { useMixerMeter } from '~/composables/useLiveMeters';
import { METER_MAX_DB } from '~/utils/meterScale';
import { dbToPos, dragDb, gestureAxis, formatGain, snapDb } from '~/utils/phoneFader';
import { scrubRate } from '~/utils/scrubRate';

const props = withDefaults(defineProps<{
  db: number;
  minDb: number;
  maxDb: number;
  mixerId?: string | null;
  mono?: boolean;
  label?: string;
}>(), { mixerId: null, mono: false, label: '' });

const emit = defineEmits<{
  (e: 'input', db: number): void;
  (e: 'reset'): void;
}>();

const host = ref<HTMLElement | null>(null);
const pos = computed(() => dbToPos(props.db, props.minDb, props.maxDb));

const marks = computed(() => [-40, -20, -10, 0, 6]
  .filter(d => d > props.minDb && d < props.maxDb)
  .map(d => ({ db: d, pct: dbToPos(d, props.minDb, props.maxDb) * 100, label: d > 0 ? `+${d}` : `${d}` })));

const left  = useMixerMeter(() => props.mixerId as any, () => 0);
const right = useMixerMeter(() => props.mixerId as any, () => (props.mono ? 0 : 1));
// The meter runs up to 0 dBFS, which is this far along the fader's travel.
const meterPct = computed(() => dbToPos(METER_MAX_DB, props.minDb, props.maxDb) * 100);
const levelPct = (db: number) => dbToPos(db, props.minDb, METER_MAX_DB) * 100;

// ---- Gesture --------------------------------------------------------------
let pointer: number | null = null;
let startX = 0;
let startY = 0;
let atDb = 0;        // unsnapped, so slow fine moves add up
let lastX = 0;
let fine = false;    // this drag went fine: 0.1 dB steps until it ends
let decided: 'fader' | 'scroll' | 'undecided' = 'undecided';
const dragging = ref(false);
/** "½×" and finer while the finger is away from the fader, else ''. */
const scrub = ref('');

function trackPx(): number {
  return Math.max(1, (host.value?.clientWidth ?? 1) - 32); // the thumb's width
}

function onDown(e: PointerEvent) {
  if (pointer !== null || (e.pointerType === 'mouse' && e.button !== 0)) return;
  pointer = e.pointerId;
  startX = e.clientX;
  startY = e.clientY;
  lastX = e.clientX;
  atDb = props.db;
  fine = false;
  // A mouse means it: take the fader at once, and a click far from the
  // thumb jumps there, as on the desk.
  if (e.pointerType === 'mouse') {
    decided = 'fader';
    begin(e);
    const r = host.value!.getBoundingClientRect();
    const at = props.minDb + ((e.clientX - r.left - 16) / trackPx()) * (props.maxDb - props.minDb);
    if (Math.abs(at - props.db) > 3) { atDb = snapDb(at, props.minDb, props.maxDb); emit('input', atDb); }
  } else {
    decided = 'undecided';
  }
}

function begin(e: PointerEvent) {
  dragging.value = true;
  try { host.value?.setPointerCapture(e.pointerId); } catch { /* fine */ }
}

function onMove(e: PointerEvent) {
  if (e.pointerId !== pointer) return;
  const dx = e.clientX - startX;
  if (decided === 'undecided') {
    decided = gestureAxis(dx, e.clientY - startY);
    if (decided === 'scroll') { end(); return; }
    if (decided === 'fader') { begin(e); lastX = e.clientX; startY = e.clientY; return; }
    return;
  }
  if (decided !== 'fader') return;
  e.preventDefault();
  const { rate, label } = scrubRate(e.clientY - startY);
  scrub.value = label;
  if (label || e.shiftKey) fine = true;
  atDb = dragDb(atDb, e.clientX - lastX, trackPx(), props.minDb, props.maxDb, e.shiftKey ? 0.25 : rate);
  lastX = e.clientX;
  emit('input', snapDb(atDb, props.minDb, props.maxDb, fine ? 0.1 : 0.5));
}

// The list must not take the finger back when it moves up or down to go fine.
function onTouchMove(e: TouchEvent) {
  if (dragging.value && e.cancelable) e.preventDefault();
}

function end() {
  scrub.value = '';
  pointer = null;
  decided = 'undecided';
  dragging.value = false;
}
function onUp(e: PointerEvent) {
  if (e.pointerId !== pointer) return;
  try { host.value?.releasePointerCapture(e.pointerId); } catch { /* fine */ }
  end();
}
function onCancel(e: PointerEvent) {
  if (e.pointerId === pointer) end();
}

function onKey(e: KeyboardEvent) {
  const step = e.shiftKey ? 0.1 : 0.5;
  const by = e.key === 'ArrowRight' || e.key === 'ArrowUp' ? step
    : e.key === 'ArrowLeft' || e.key === 'ArrowDown' ? -step : 0;
  if (!by) return;
  e.preventDefault();
  emit('input', snapDb(props.db + by, props.minDb, props.maxDb, step));
}
</script>

<style scoped>
.pf {
  position: relative;
  height: 44px;
  padding: 0 16px;
  /* Vertical swipes scroll the list; sideways ones are decided in onMove. */
  touch-action: pan-y;
  user-select: none;
  -webkit-user-select: none;
  outline: none;
}
.pf:focus-visible .pf__thumb span { box-shadow: 0 0 0 3px var(--color-accent); }
.pf__track {
  position: absolute;
  left: 16px;
  right: 16px;
  top: 10px;
  bottom: 10px;
  border-radius: 4px;
  background: var(--color-background, #111);
  border: 1px solid var(--color-border, #444);
  overflow: hidden;
}
.pf__fill {
  position: absolute;
  inset: 0 auto 0 0;
  background: color-mix(in srgb, var(--bus, var(--color-accent)) 22%, transparent);
}
.pf__mark {
  position: absolute;
  top: 0;
  bottom: 0;
  width: 1px;
  background: color-mix(in srgb, var(--color-text-secondary, #aaa) 35%, transparent);
}
.pf__mark span {
  position: absolute;
  top: 1px;
  left: 3px;
  font-size: 9px;
  line-height: 1;
  color: var(--color-text-secondary, #aaa);
  font-variant-numeric: tabular-nums;
}
.pf__mark--unity { background: var(--color-text-secondary, #aaa); width: 2px; }
.pf__meters {
  position: absolute;
  left: 0;
  bottom: 2px;
  display: flex;
  flex-direction: column;
  gap: 2px;
}
.pf__meter {
  position: relative;
  height: 3px;
  /* Green to -18 dBFS, yellow to -6, red to 0: the desk's bands, fixed to
     the scale; the level uncovers them from the left. */
  background: linear-gradient(90deg, #24a148 0 70%, #f1c21b 70% 90%, #da1e28 90% 100%);
  border-radius: 1px;
}
.pf__meter span {
  position: absolute;
  top: 0;
  right: 0;
  bottom: 0;
  background: var(--color-background, #111);
  transition: width 60ms linear;
}
.pf__thumb {
  position: absolute;
  top: 0;
  bottom: 0;
  width: 32px;
  /* left = level × (width − thumb): its centre then sits on the level along
     the track, which is inset by half a thumb on each side. */
  display: flex;
  align-items: center;
  justify-content: center;
  pointer-events: none;
}
.pf__thumb span {
  width: 14px;
  height: 36px;
  border-radius: 4px;
  background: linear-gradient(180deg, #f4f4f4, #c6c6c6);
  border: 1px solid #6f6f6f;
  box-shadow: 0 1px 3px rgba(0, 0, 0, 0.6), inset 0 -1px 0 rgba(0, 0, 0, 0.2);
  position: relative;
}
.pf__thumb span::after {
  content: '';
  position: absolute;
  left: 2px;
  right: 2px;
  top: 50%;
  height: 2px;
  margin-top: -1px;
  background: var(--bus, var(--color-accent));
}
.pf__scrub {
  position: absolute;
  right: 22px;
  top: 14px;
  padding: 1px 5px;
  border-radius: 4px;
  background: var(--color-accent);
  color: #fff;
  font-size: 12px;
  font-weight: 700;
  line-height: 14px;
  pointer-events: none;
}
.pf__scrub--left { right: auto; left: 22px; }
.pf--active .pf__thumb span { transform: scale(1.08); }
</style>
