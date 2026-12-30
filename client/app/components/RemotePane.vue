<template>
  <!--
    The Remote pane: buttons and live faders for the desk, on a raster.

    Mobile first. The raster has a fixed number of columns at every width, so
    a layout composed on a tablet keeps its shape on a phone, only smaller;
    rows are about as tall as a column is wide, so a 1×1 button is a thumb-
    sized square there. Every control is a rectangle of whole cells.

    Arranging is a mode (Edit layout), never something a stray touch can do
    during a show: in it, tiles stop firing and can be dragged by the body to
    move or by the corner to resize, snapping to the raster; whatever they
    land on moves down to make room. Tapping a tile opens its settings. The
    arrow keys move the selected tile, Shift+arrows resize it. Show Mode
    hides the whole affordance.
  -->
  <div class="remote-pane" :class="{ 'remote-pane--editing': editing, 'remote-pane--editor-open': editing && !!selected }">
    <div class="remote-header">
      <div class="remote-title">
        <h2>{{ t('remote.title') }}</h2>
        <span v-if="offlineCount" class="remote-offline" role="status" :title="offlineTitle">
          <span class="material-symbols-rounded" aria-hidden="true">wifi_off</span>
          <span class="remote-offline__text">{{ t('remote.offlineCount', { count: offlineCount }) }}</span>
        </span>
      </div>
      <div class="remote-actions">
        <button
          v-if="canEdit"
          type="button"
          class="remote-btn"
          :class="{ 'remote-btn--on': editing }"
          :aria-pressed="editing"
          :aria-label="editing ? t('remote.done') : t('remote.editLayout')"
          :title="editing ? t('remote.done') : t('remote.editLayout')"
          @click="toggleEditing"
        >
          <span class="material-symbols-rounded" aria-hidden="true">{{ editing ? 'check' : 'edit' }}</span>
          <span class="remote-btn__text">{{ editing ? t('remote.done') : t('remote.editLayout') }}</span>
        </button>
        <PaneControls pane="remote" :divided="canEdit" />
      </div>
    </div>

    <!-- Arranging: what can be added, and how wide the raster is. -->
    <div v-if="editing" class="remote-toolbar" role="toolbar" :aria-label="t('remote.toolbar')">
      <button type="button" class="remote-btn" :disabled="full" @click="addControl('action')">
        <span class="material-symbols-rounded" aria-hidden="true">smart_button</span>
        <span class="remote-btn__text">{{ t('remote.addButton') }}</span>
      </button>
      <button type="button" class="remote-btn" :disabled="full || levelConnections.length === 0"
              :title="levelConnections.length === 0 ? t('remote.noLevelConnections') : undefined"
              @click="addControl('level')">
        <span class="material-symbols-rounded" aria-hidden="true">tune</span>
        <span class="remote-btn__text">{{ t('remote.addFader') }}</span>
      </button>
      <button type="button" class="remote-btn" :disabled="full" @click="addControl('label')">
        <span class="material-symbols-rounded" aria-hidden="true">title</span>
        <span class="remote-btn__text">{{ t('remote.addLabel') }}</span>
      </button>
      <span class="remote-columns">
        <span class="remote-columns__label" id="remote-columns-label">{{ t('remote.columns') }}</span>
        <button type="button" class="remote-btn remote-btn--icon" :aria-label="t('remote.fewerColumns')"
                :disabled="layout.columns <= limits.minColumns" @click="setColumns(layout.columns - 1)">
          <span class="material-symbols-rounded" aria-hidden="true">remove</span>
        </button>
        <output class="remote-columns__value" aria-labelledby="remote-columns-label">{{ layout.columns }}</output>
        <button type="button" class="remote-btn remote-btn--icon" :aria-label="t('remote.moreColumns')"
                :disabled="layout.columns >= limits.maxColumns" @click="setColumns(layout.columns + 1)">
          <span class="material-symbols-rounded" aria-hidden="true">add</span>
        </button>
      </span>
    </div>
    <p v-if="error" class="remote-error" role="alert">
      <span class="material-symbols-rounded" aria-hidden="true">error</span>{{ error }}
    </p>

    <div ref="scrollEl" class="remote-scroll">
      <div v-if="!available" class="remote-empty">
        <span class="material-symbols-rounded remote-empty__icon" aria-hidden="true">settings_remote</span>
        <p class="remote-empty__title">{{ t('remote.unavailableTitle') }}</p>
        <p class="remote-empty__hint">{{ t('remote.unavailableHint') }}</p>
        <button type="button" class="remote-btn" @click="openSettings('connections')">
          <span class="material-symbols-rounded" aria-hidden="true">cable</span>
          <span class="remote-btn__text">{{ t('remote.openConnections') }}</span>
        </button>
      </div>
      <div v-else-if="shown.length === 0 && !editing" class="remote-empty">
        <span class="material-symbols-rounded remote-empty__icon" aria-hidden="true">dashboard_customize</span>
        <p class="remote-empty__title">{{ t('remote.emptyTitle') }}</p>
        <p class="remote-empty__hint">{{ canEdit ? t('remote.emptyHint') : t('remote.emptyHintShow') }}</p>
      </div>

      <div
        v-else
        ref="gridEl"
        class="remote-grid"
        :style="{ height: `${gridHeight}px`, '--remote-gap': `${GAP}px` }"
      >
        <!-- The raster itself, only while arranging. -->
        <template v-if="editing">
          <div
            v-for="cell in ghostCells"
            :key="cell.key"
            class="remote-ghost"
            :style="boxStyle(cell)"
            aria-hidden="true"
          ></div>
        </template>

        <div
          v-for="c in shown"
          :key="c.id"
          class="remote-cell"
          :class="{
            'remote-cell--selected': editing && selectedId === c.id,
            'remote-cell--dragging': drag?.id === c.id,
          }"
          :style="boxStyle(c)"
        >
          <RemoteActionTile v-if="c.kind === 'action'" :control="c" :editing="editing" :blocked="blocked(c)" />
          <RemoteLevelTile v-else-if="c.kind === 'level'" :control="c" :editing="editing" :blocked="blocked(c)"
                           :cell-aspect="aspect(c)" />
          <div v-else class="remote-label" :style="c.color ? { '--rlabel-color': c.color } : undefined">
            <span>{{ c.label }}</span>
          </div>

          <!-- Arranging: the whole tile drags, the corner resizes. -->
          <div
            v-if="editing"
            class="remote-handle"
            role="button"
            tabindex="0"
            :aria-label="t('remote.arrangeLabel', { name: c.label || kindName(c) })"
            :aria-describedby="hintId"
            @pointerdown="startDrag($event, c, 'move')"
            @keydown="onTileKey($event, c)"
          >
            <span
              class="remote-resize"
              aria-hidden="true"
              @pointerdown.stop="startDrag($event, c, 'resize')"
            ><span class="material-symbols-rounded">open_in_full</span></span>
          </div>
        </div>
      </div>
      <p v-if="editing" :id="hintId" class="remote-hint">{{ t('remote.arrangeHint') }}</p>
    </div>

    <RemoteControlEditor
      v-if="editing && selected"
      :key="selected.id"
      :control="selected"
      :columns="layout.columns"
      :limits="limits"
      @save="onEditorSave"
      @delete="removeControl(selected.id)"
      @duplicate="duplicateControl(selected)"
      @close="selectedId = null"
    />
  </div>
</template>

<script setup lang="ts">
import type { RemoteCell, RemoteControl, RemoteControlKind, RemoteLayout } from '~/types/remote';
import { defaultsFor, eventActions } from '~/utils/events';
import { cellsFor, clampCell, firstFreeSpot, newControlId, rowsUsed, settle } from '~/utils/remoteGrid';
import PaneControls from './PaneControls.vue';
import RemoteActionTile from './RemoteActionTile.vue';
import RemoteLevelTile from './RemoteLevelTile.vue';
import RemoteControlEditor from './RemoteControlEditor.vue';

const { t } = useLocalization();
const { uiMode } = useUiMode();
const { open: openSettings } = useSettingsPage();
const {
  layout, limits, available, levelConnections, remoteConnections, offline,
  blockedReason, saveLayout, acquireWatch, releaseWatch, pluginOf,
} = useRemote();

const canEdit = computed(() => uiMode.value !== 'playback');
const editing = ref(false);
watch(canEdit, (c) => { if (!c) editing.value = false; });
function toggleEditing() {
  editing.value = !editing.value;
  if (!editing.value) selectedId.value = null;
}

const hintId = useId();
const error = ref('');
let errorTimer: ReturnType<typeof setTimeout> | null = null;
function showError(e: unknown) {
  error.value = (e as any)?.message ?? String(e);
  if (errorTimer) clearTimeout(errorTimer);
  errorTimer = setTimeout(() => { error.value = ''; }, 6000);
}

const offlineCount = computed(() =>
  Object.keys(offline.value).filter(id => remoteConnections.value.some(c => c.id === id)).length);
const offlineTitle = computed(() => Object.entries(offline.value)
  .map(([id, why]) => `${remoteConnections.value.find(c => c.id === id)?.name ?? id}: ${why}`).join('\n'));

const blocked = (c: RemoteControl) => (c.kind === 'label' ? '' : blockedReason(c, t));
const kindName = (c: RemoteControl) =>
  t(c.kind === 'action' ? 'remote.button' : c.kind === 'level' ? 'remote.fader' : 'remote.label');

// ---- Geometry ----------------------------------------------------------
const GAP = 8;
const PAD = 12;
const gridEl = ref<HTMLElement | null>(null);
const scrollEl = ref<HTMLElement | null>(null);
const width = ref(0);
let observer: ResizeObserver | null = null;

const cellW = computed(() => {
  const cols = layout.value.columns;
  return Math.max(8, (width.value - PAD * 2 - GAP * (cols - 1)) / cols);
});
// About square, within what a thumb can hit and a wide screen can afford.
const rowH = computed(() => Math.round(Math.min(150, Math.max(56, cellW.value))));

// While dragging, the layout as it would land; otherwise the show's.
const preview = ref<RemoteControl[] | null>(null);
const shown = computed<RemoteControl[]>(() => preview.value ?? layout.value.controls);

const drawnRows = computed(() => {
  const used = rowsUsed(shown.value);
  return Math.min(limits.value.maxRows, editing.value ? Math.max(used + 2, 4) : Math.max(used, 1));
});
const gridHeight = computed(() => PAD * 2 + drawnRows.value * rowH.value + (drawnRows.value - 1) * GAP);

const ghostCells = computed(() => {
  const out: (RemoteCell & { key: string })[] = [];
  for (let y = 0; y < drawnRows.value; y++)
    for (let x = 0; x < layout.value.columns; x++) out.push({ x, y, w: 1, h: 1, key: `${x}:${y}` });
  return out;
});

function boxStyle(c: RemoteCell) {
  return {
    left: `${PAD + c.x * (cellW.value + GAP)}px`,
    top: `${PAD + c.y * (rowH.value + GAP)}px`,
    width: `${c.w * cellW.value + (c.w - 1) * GAP}px`,
    height: `${c.h * rowH.value + (c.h - 1) * GAP}px`,
  };
}
const aspect = (c: RemoteCell) =>
  (c.w * cellW.value + (c.w - 1) * GAP) / Math.max(1, c.h * rowH.value + (c.h - 1) * GAP);

function measure() {
  const el = scrollEl.value;
  if (el) width.value = el.clientWidth;
}

// ---- Saving --------------------------------------------------------------
const full = computed(() => layout.value.controls.length >= limits.value.maxControls);

async function commit(next: RemoteLayout): Promise<boolean> {
  try {
    await saveLayout(next);
    return true;
  } catch (e) {
    showError(e);
    return false;
  }
}

/** The layout with `changed` in place, made room for; null if it can't fit. */
function placed(controls: RemoteControl[], fixedId: string | null, columns = layout.value.columns) {
  return settle(controls, fixedId, columns, limits.value.maxRows, limits.value.maxRowSpan);
}

async function setColumns(n: number) {
  const columns = Math.min(limits.value.maxColumns, Math.max(limits.value.minColumns, n));
  const next = placed(layout.value.controls, null, columns);
  if (!next) { showError(t('remote.noRoom')); return; }
  await commit({ columns, controls: next });
}

// ---- Selecting and editing ---------------------------------------------
const selectedId = ref<string | null>(null);
const selected = computed(() => layout.value.controls.find(c => c.id === selectedId.value) ?? null);

function defaultsForKind(kind: RemoteControlKind): Partial<RemoteControl> {
  if (kind === 'action') {
    const conn = remoteConnections.value[0];
    const action = eventActions(pluginOf(conn?.plugin))[0];
    return {
      w: 1, h: 1, label: t('remote.newButton'),
      steps: conn && action ? [{ connectionId: conn.id, action: action.id, options: defaultsFor(action.fields) }] : [],
    };
  }
  if (kind === 'level') {
    const conn = levelConnections.value[0];
    const level = pluginOf(conn?.plugin)?.levels?.[0];
    const options = defaultsFor(level?.fields);
    return {
      w: 1, h: Math.min(3, limits.value.maxRowSpan), label: t('remote.newFader'),
      connectionId: conn?.id ?? '', level: level?.id ?? '', options,
    };
  }
  return { w: Math.min(layout.value.columns, 2), h: 1, label: t('remote.newLabel') };
}

async function addControl(kind: RemoteControlKind) {
  const base = defaultsForKind(kind);
  const w = Math.min(base.w ?? 1, layout.value.columns);
  const h = base.h ?? 1;
  const spot = firstFreeSpot(layout.value.controls, layout.value.columns, w, h, limits.value.maxRows);
  if (!spot) { showError(t('remote.noRoom')); return; }
  const id = newControlId(new Set(layout.value.controls.map(c => c.id)));
  const control = { ...base, id, kind, x: spot.x, y: spot.y, w, h, label: base.label ?? '' } as RemoteControl;
  if (await commit({ columns: layout.value.columns, controls: [...layout.value.controls, control] })) {
    selectedId.value = id;
  }
}

async function onEditorSave(next: RemoteControl) {
  const controls = layout.value.controls.map(c => (c.id === next.id ? next : c));
  const fitted = placed(controls, next.id);
  if (!fitted) { showError(t('remote.noRoom')); return; }
  if (await commit({ columns: layout.value.columns, controls: fitted })) selectedId.value = null;
}

async function removeControl(id: string) {
  if (await commit({ columns: layout.value.columns, controls: layout.value.controls.filter(c => c.id !== id) })) {
    selectedId.value = null;
  }
}

async function duplicateControl(c: RemoteControl) {
  const spot = firstFreeSpot(layout.value.controls, layout.value.columns, c.w, c.h, limits.value.maxRows);
  if (!spot) { showError(t('remote.noRoom')); return; }
  const id = newControlId(new Set(layout.value.controls.map(x => x.id)));
  const copy: RemoteControl = { ...JSON.parse(JSON.stringify(c)), id, x: spot.x, y: spot.y };
  if (await commit({ columns: layout.value.columns, controls: [...layout.value.controls, copy] })) {
    selectedId.value = id;
  }
}

// ---- Dragging --------------------------------------------------------------
const drag = ref<{ id: string; mode: 'move' | 'resize' } | null>(null);
const DRAG_START_PX = 6;

function startDrag(e: PointerEvent, c: RemoteControl, mode: 'move' | 'resize') {
  if (e.button > 0) return;
  const target = e.currentTarget as HTMLElement;
  e.preventDefault();
  try { target.setPointerCapture(e.pointerId); } catch { /* best effort */ }
  const startX = e.clientX, startY = e.clientY;
  const origin: RemoteCell = { x: c.x, y: c.y, w: c.w, h: c.h };
  const base = layout.value.controls;
  let moved = false;
  let last = '';

  const onMove = (ev: PointerEvent) => {
    if (ev.pointerId !== e.pointerId) return;
    const dxPx = ev.clientX - startX, dyPx = ev.clientY - startY;
    if (!moved && Math.hypot(dxPx, dyPx) < DRAG_START_PX) return;
    if (!moved) { moved = true; drag.value = { id: c.id, mode }; }
    const dx = cellsFor(dxPx, cellW.value, GAP), dy = cellsFor(dyPx, rowH.value, GAP);
    const want = mode === 'move'
      ? { ...origin, x: origin.x + dx, y: origin.y + dy }
      : { ...origin, w: origin.w + dx, h: origin.h + dy };
    const cell = clampCell(want, layout.value.columns, limits.value.maxRows, limits.value.maxRowSpan);
    const key = `${cell.x},${cell.y},${cell.w},${cell.h}`;
    if (key === last) return;
    last = key;
    const next = placed(base.map(x => (x.id === c.id ? { ...x, ...cell } : x)), c.id);
    if (next) preview.value = next;
    autoScroll(ev.clientY);
  };

  const finish = async (ev: PointerEvent, cancelled: boolean) => {
    if (ev.pointerId !== e.pointerId) return;
    target.removeEventListener('pointermove', onMove);
    target.removeEventListener('pointerup', onUp);
    target.removeEventListener('pointercancel', onCancel);
    try { target.releasePointerCapture(e.pointerId); } catch { /* released */ }
    const result = preview.value;
    drag.value = null;
    if (!moved) {
      preview.value = null;
      if (!cancelled) selectedId.value = selectedId.value === c.id ? null : c.id;
      return;
    }
    if (cancelled || !result || JSON.stringify(result) === JSON.stringify(base)) {
      preview.value = null;
      return;
    }
    // Keep showing where it landed until the save comes back.
    await commit({ columns: layout.value.columns, controls: result });
    preview.value = null;
  };
  const onUp = (ev: PointerEvent) => { void finish(ev, false); };
  const onCancel = (ev: PointerEvent) => { void finish(ev, true); };
  target.addEventListener('pointermove', onMove);
  target.addEventListener('pointerup', onUp);
  target.addEventListener('pointercancel', onCancel);
}

// Dragging a tile towards the top or bottom edge scrolls the raster.
function autoScroll(clientY: number) {
  const el = scrollEl.value;
  if (!el) return;
  const r = el.getBoundingClientRect();
  const zone = 40;
  if (clientY < r.top + zone) el.scrollTop -= 12;
  else if (clientY > r.bottom - zone) el.scrollTop += 12;
}

// ---- Keyboard arranging ----------------------------------------------------
async function onTileKey(e: KeyboardEvent, c: RemoteControl) {
  if (e.key === 'Enter' || e.key === ' ') {
    e.preventDefault();
    selectedId.value = c.id;
    return;
  }
  const d: Record<string, [number, number]> = {
    ArrowLeft: [-1, 0], ArrowRight: [1, 0], ArrowUp: [0, -1], ArrowDown: [0, 1],
  };
  const step = d[e.key];
  if (!step) return;
  e.preventDefault();
  const want = e.shiftKey
    ? { x: c.x, y: c.y, w: c.w + step[0], h: c.h + step[1] }
    : { x: c.x + step[0], y: c.y + step[1], w: c.w, h: c.h };
  const cell = clampCell(want, layout.value.columns, limits.value.maxRows, limits.value.maxRowSpan);
  if (cell.x === c.x && cell.y === c.y && cell.w === c.w && cell.h === c.h) return;
  const next = placed(layout.value.controls.map(x => (x.id === c.id ? { ...x, ...cell } : x)), c.id);
  if (!next) { showError(t('remote.noRoom')); return; }
  await commit({ columns: layout.value.columns, controls: next });
  // Focus stays on the moved tile's handle (it is keyed by id, so it survives).
}

// ---- Lifecycle -------------------------------------------------------------
onMounted(() => {
  acquireWatch();
  measure();
  if (typeof ResizeObserver !== 'undefined' && scrollEl.value) {
    observer = new ResizeObserver(measure);
    observer.observe(scrollEl.value);
  }
});
onBeforeUnmount(() => {
  releaseWatch();
  observer?.disconnect();
  if (errorTimer) clearTimeout(errorTimer);
});

// A layout changed by another operator while this one is arranging: the
// selection follows the control, and goes if the control did.
watch(() => layout.value.controls.map(c => c.id).join(','), () => {
  if (selectedId.value && !layout.value.controls.some(c => c.id === selectedId.value)) selectedId.value = null;
});
</script>

<style scoped lang="scss">
.remote-pane {
  // The editor turns from a bottom sheet into a side panel where this is wide.
  container: remote-pane / inline-size;
  position: relative;
  width: 100%;
  height: 100%;
  display: flex;
  flex-direction: column;
  background-color: var(--color-background);
  min-width: 0;
}

.remote-header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacing-sm);
  padding: 0 var(--spacing-md);
  // The same height as the other panes' headers, so they line up.
  height: 60px;
  flex: 0 0 auto;
  box-sizing: border-box;
  border-bottom: 1px solid var(--color-border);
  background-color: var(--color-surface);

  h2 {
    font-size: 18px;
    font-weight: 600;
    white-space: nowrap;
    overflow: hidden;
    text-overflow: ellipsis;
    min-width: 0;
    margin: 0;
  }
}

.remote-title {
  display: flex;
  align-items: center;
  gap: var(--spacing-sm);
  min-width: 0;
}

.remote-offline {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  color: var(--color-warning);
  font-size: 12px;
  white-space: nowrap;

  .material-symbols-rounded { font-size: 18px; }
}

.remote-actions {
  display: flex;
  align-items: center;
  gap: var(--spacing-xs);
  flex: 0 0 auto;
}

.remote-btn {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  min-height: 36px;
  padding: 0 12px;
  border: 1px solid var(--color-border);
  border-radius: var(--border-radius-md);
  background: var(--color-background);
  color: var(--color-text-primary);
  font: inherit;
  font-size: 13px;
  font-weight: 600;
  text-decoration: none;
  cursor: pointer;
  white-space: nowrap;

  .material-symbols-rounded { font-size: 20px; }

  &:hover:not(:disabled) { background: var(--color-surface-hover); }
  &:disabled { opacity: 0.45; cursor: default; }
  &:focus-visible { outline: 2px solid var(--color-accent); outline-offset: 1px; }
}

.remote-btn--on {
  background: var(--color-accent);
  border-color: var(--color-accent);
  color: var(--color-on-accent, #fff);

  &:hover:not(:disabled) { background: var(--color-accent-hover, var(--color-accent)); }
}

.remote-btn--icon {
  padding: 0;
  width: 36px;
  justify-content: center;
}

.remote-toolbar {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--spacing-xs) var(--spacing-sm);
  padding: var(--spacing-sm) var(--spacing-md);
  border-bottom: 1px solid var(--color-border);
  background: var(--color-surface);
}

.remote-columns {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  margin-left: auto;
  font-size: 13px;
  color: var(--color-text-secondary);
}

.remote-columns__value {
  min-width: 2ch;
  text-align: center;
  font-weight: 700;
  color: var(--color-text-primary);
  font-variant-numeric: tabular-nums;
}

.remote-error {
  display: flex;
  align-items: center;
  gap: 6px;
  margin: 0;
  padding: 6px var(--spacing-md);
  font-size: 13px;
  color: var(--color-danger);
  background: color-mix(in srgb, var(--color-danger) 12%, var(--color-surface));

  .material-symbols-rounded { font-size: 18px; }
}

.remote-scroll {
  position: relative;
  flex: 1 1 auto;
  overflow-y: auto;
  overflow-x: hidden;
  -webkit-overflow-scrolling: touch;
}

.remote-grid {
  position: relative;
  width: 100%;
}

// Where the editor is a side panel (RemoteControlEditor), the raster makes
// room for it rather than hiding its right-hand columns underneath.
@container remote-pane (min-width: 760px) {
  .remote-pane--editor-open .remote-scroll { margin-right: 380px; }
}

.remote-ghost {
  position: absolute;
  border: 1px dashed color-mix(in srgb, var(--color-text-secondary) 35%, transparent);
  border-radius: var(--border-radius-lg);
  box-sizing: border-box;
}

.remote-cell {
  position: absolute;
  box-sizing: border-box;
  transition: left 120ms ease, top 120ms ease, width 120ms ease, height 120ms ease;
}

.remote-cell--dragging {
  transition: none;
  z-index: 2;
  filter: drop-shadow(0 6px 14px rgba(0, 0, 0, 0.45));
}

.remote-cell--selected .remote-handle {
  box-shadow: inset 0 0 0 3px var(--color-accent);
}

.remote-handle {
  position: absolute;
  inset: 0;
  border-radius: var(--border-radius-lg);
  cursor: grab;
  touch-action: none;
  outline: none;
  background: color-mix(in srgb, var(--color-background) 18%, transparent);
  box-shadow: inset 0 0 0 1px color-mix(in srgb, var(--color-text-primary) 25%, transparent);

  &:focus-visible { box-shadow: inset 0 0 0 3px var(--color-accent); }
}

.remote-cell--dragging .remote-handle { cursor: grabbing; }

.remote-resize {
  position: absolute;
  right: 0;
  bottom: 0;
  width: 32px;
  height: 32px;
  display: flex;
  align-items: center;
  justify-content: center;
  border-radius: var(--border-radius-lg) 0 var(--border-radius-lg) 0;
  background: var(--color-accent);
  color: var(--color-on-accent, #fff);
  cursor: nwse-resize;
  touch-action: none;

  .material-symbols-rounded { font-size: 16px; transform: rotate(90deg); }
}

.remote-label {
  --rlabel-color: var(--color-text-secondary);
  width: 100%;
  height: 100%;
  display: flex;
  align-items: flex-end;
  padding: 0 4px 6px;
  box-sizing: border-box;
  border-bottom: 2px solid var(--rlabel-color);
  color: var(--rlabel-color);
  font-weight: 700;
  font-size: 13px;
  letter-spacing: 0.06em;
  text-transform: uppercase;

  span {
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
}

.remote-empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: var(--spacing-sm);
  height: 100%;
  min-height: 240px;
  padding: var(--spacing-lg);
  box-sizing: border-box;
  text-align: center;
  color: var(--color-text-secondary);
}

.remote-empty__icon { font-size: 48px; opacity: 0.6; }
.remote-empty__title { margin: 0; font-weight: 600; color: var(--color-text-primary); }
.remote-empty__hint { margin: 0; font-size: 13px; max-width: 36ch; }

.remote-hint {
  margin: 0;
  padding: 0 var(--spacing-md) var(--spacing-md);
  font-size: 12px;
  color: var(--color-text-secondary);
}

// A phone: the labels on the header buttons go, the icons stay.
@media (max-width: 520px) {
  .remote-header { padding: 0 var(--spacing-sm); }
  .remote-header .remote-btn__text { display: none; }
  .remote-header .remote-btn { padding: 0; width: 40px; min-height: 40px; justify-content: center; }
  .remote-offline__text { display: none; }
  .remote-toolbar { padding: var(--spacing-xs) var(--spacing-sm); }
  .remote-toolbar .remote-btn { min-height: 40px; }
}
</style>
