<template>
  <!--
    The mixer: a bank of channel strips, one per bus, with the Preview and
    Master buses pinned to the right.

    Strips are buses, not cues. A cue is transient — it starts and stops
    constantly during a show — so a mixer whose strips appeared and vanished
    mid-show would be unusable. What feeds a bus is shown in the channel
    details view instead.
  -->
  <div class="mixer">
    <!-- The same header as the playlist and the cart player: title left,
         labelled buttons right, identical padding and height so the three
         views line up across the workspace. It sits above both the rail and
         the channel view, which keeps its own bus header below this one. -->
    <!-- On a phone in Show Mode the header would hold nothing but the PFL
         clear; it only appears while something is in the phones. -->
    <header v-if="!(isCompact && showMode && pflCount === 0)" class="mixer-header">
      <h2>{{ t('mixer.title') }}</h2>
      <div class="mixer-header-right">
        <MixerActions
          class="mixer-header-actions"
          :editable="!(isCompact && showMode)"
          :pfl-count="pflCount"
          @add="addBus"
          @clear-pfl="clearPfl"
          @output-map="openOutputMap()"
        />
        <PaneControls pane="mixer" :in-window="detached" />
      </div>
    </header>

    <!-- The channel view replaces the rail rather than sharing the window with
         it. Splitting the height between the two left the strips half-height
         in the one mode that has room for them, and put the fader you were
         adjusting somewhere different from where you grabbed it. Here the rail
         is always full height, and opening a channel swaps to a view whose own
         left column is that channel. -->
    <MixerChannelDetails
      v-if="detailsBus"
      :bus="detailsBus"
      :buses="orderedBuses"
      :outputs="outputMap"
      @patch="onPatch"
      @delete="onDelete"
      @set-role="onSetRole"
      @select="showChannel"
      @close="detailsId = ''"
      @open-output-map="openOutputMap()"
    />

    <!-- A phone: rows instead of strips, the fader across the screen's width
         (MixerPhoneRow.vue). Same buses, same order, same calls; the desk's
         rail is untouched. Preview and Master stay pinned below the list. -->
    <div v-else-if="isCompact" class="mixer__phone">
      <div class="mixer__phonelist">
        <MixerPhoneRow
          v-for="bus in railBuses"
          :key="bus.id"
          :bus="bus"
          :show-mode="showMode"
          @patch="onPatch"
          @open="openDetails"
        />
      </div>
      <div class="mixer__phonepinned">
        <MixerPhoneRow
          v-for="bus in pinnedBuses"
          :key="bus.id"
          :bus="bus"
          :show-mode="showMode"
          @patch="onPatch"
          @open="openDetails"
        />
      </div>
    </div>

    <div v-else class="mixer__body">
      <!-- The rail: every bus without a role, in `order`. Strips are dragged
           by their grip to reorder; the marker shows where the drop lands. -->
      <div ref="railEl" class="mixer__strips">
        <MixerStrip
          v-for="bus in railBuses"
          :key="bus.id"
          :bus="bus"
          :buses="buses"
          :outputs="outputMap"
          :selected="bus.id === selectedId"
          :dragging="drag?.id === bus.id"
          @select="selectedId = $event"
          @open="openDetails"
          @patch="onPatch"
          @delete="onDelete"
          @set-role="onSetRole"
          @drag-start="onDragStart"
          @open-output-map="openOutputMap()"
        />
        <p v-if="railBuses.length === 0" class="mixer__empty">{{ t('mixer.empty') }}</p>
        <div
          v-if="drag && dropMarkerLeft !== null"
          class="mixer__dropmark"
          :style="{ left: dropMarkerLeft + 'px' }"
        ></div>
      </div>

      <!-- Preview and Master, pinned right — the same component as every
           other strip, so they have the same rows at the same heights and
           their faders line up with the rail's. They are ordinary buses
           that hold a role (D24): Preview is where PFL and cue pre-listen
           land, and its fader is the headphone level; Master is the house
           and where every unassigned cue plays. A role can be moved to any
           rail strip from its ⋮ menu, and the strips swap places here. -->
      <div class="mixer__master">
        <MixerStrip
          v-for="bus in pinnedBuses"
          :key="bus.id"
          :bus="bus"
          :buses="buses"
          :outputs="outputMap"
          :selected="bus.id === selectedId"
          @select="selectedId = $event"
          @open="openDetails"
          @patch="onPatch"
          @delete="onDelete"
          @set-role="onSetRole"
          @open-output-map="openOutputMap()"
        />
      </div>
    </div>
  </div>
</template>

<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref } from 'vue';
import type { Bus } from '~/types/project';
import type { OutputMap } from '~/composables/useLiveplayServer';
import MixerStrip from './MixerStrip.vue';
import MixerChannelDetails from './MixerChannelDetails.vue';
import MixerActions from './MixerActions.vue';
import MixerPhoneRow from './MixerPhoneRow.vue';
import PaneControls from './PaneControls.vue';

const props = withDefaults(
  defineProps<{ mode?: 'side' | 'full'; detached?: boolean }>(),
  { mode: 'side', detached: false },
);
const emit = defineEmits<{ (e: 'mode', mode: 'side' | 'full'): void }>();

// Opening the channel view from a docked pane expands the mixer first — it
// needs the whole workspace, and silently rendering it crushed was worse than
// not showing it. The workspace's Restore brings the other panes back.
function openDetails(id: string) {
  selectedId.value = id;
  detailsId.value  = id;
  if (props.mode !== 'full') emit('mode', 'full');
}

// The select row and the arrows move the channel view without leaving it.
function showChannel(id: string) {
  if (!id) return;
  selectedId.value = id;
  detailsId.value  = id;
}

const server = useLiveplayServer();
const { t } = useLocalization();
// On a phone the mixer is a list of rows (MixerPhoneRow.vue) rather than the
// rail, and there Show Mode does apply: it hides what reroutes the show (add
// bus, outputs, the channel view's way in), leaving levels, mute and PFL.
const { isCompact } = useCompactLayout();
const { uiMode } = useUiMode();
const showMode = computed(() => uiMode.value === 'playback');
// On the desk, the mixer deliberately does NOT read useUiMode(). Show Mode hides edit
// affordances and enlarges touch targets elsewhere, but a mixer strip is not
// a target you hit once — it is a position you learn, and the rail has to
// stay the same rail in both modes.

// Shared rather than local: switching between docked and full swaps which
// MixerPanel instance is mounted, so a local ref would be destroyed with the
// old one and the selection would be lost exactly when opening details forces
// that switch — which looked like needing to click twice.
const selectedId  = useState<string>('liveplay:mixerSelectedBus', () => '');
// Which channel the channel view is showing; empty means the rail.
const detailsId   = useState<string>('liveplay:mixerDetailsBus', () => '');
// The machine's output map, for the strips' pickers; null until fetched.
const outputMap   = ref<OutputMap | null>(null);
// The output map is a Settings pane now, not a modal this panel owns, so
// "edit hardware outputs" is a deep link rather than a local flag. Outputs are
// configuration and belong with the rest of it; the mixer keeps the way IN,
// because the mixer is where an unbound bus is visible, but it is no longer
// the only place the map can be reached.
const openOutputMap = () => useSettingsPage().open('outputs');

const buses = computed<Bus[]>(() => server.buses ?? []);

// The rail is every bus without a role, in order. Deliberately NOT filtered
// on mixerId: a bus is a bus whether or not the engine currently has a strip
// for it, and MixerStrip already renders the strip-less state. Hiding them
// meant a single fetch that caught the server mid-rebuild emptied the whole
// rail, and nothing refetched until the panel was remounted — which is why
// expanding or undocking appeared to "fix" it.
const railBuses = computed(() =>
  buses.value.filter(b => !b.master && !b.preview).sort((a, b) => a.order - b.order));

// The pinned pair: Preview, then Master, at the right-hand end — as a desk
// puts its monitor section beside the main fader. Either is absent only
// while the first fetch is in flight; the server guarantees one of each.
const pinnedBuses = computed(() => {
  const out: Bus[] = [];
  const preview = buses.value.find(b => b.preview);
  const master  = buses.value.find(b => b.master);
  if (preview) out.push(preview);
  if (master)  out.push(master);
  return out;
});

// Rail then pinned: the order the channel view steps through and the order
// of its select row, matching what the eye sees left to right.
const orderedBuses = computed(() => [...railBuses.value, ...pinnedBuses.value]);

// Anything currently in the phones. Drives the clear control, which exists
// because PFL is additive and silent about it: three channels tapped from
// three different windows sound like one muddled headphone mix with no single
// button lit to explain it.
const pflCount = computed(() => buses.value.reduce((n, b) => n + (b.pfl ? 1 : 0), 0));

async function clearPfl() {
  await server.clearAllPfl();
}

// The channel view takes the whole window, so it is only ever entered in full
// mode — a docked side pane has nowhere to put the processing panels.
//
// Which channel it shows is deliberately separate from which strip is
// highlighted. When they were the same value, any click on a strip yanked the
// whole window out of the rail and into the channel view; you now have to ask
// for it, via the strip's button or the select row at the bottom.
const detailsBus = computed(() =>
  props.mode === 'full'
    ? buses.value.find(b => b.id === detailsId.value) ?? null
    : null);

// Refetched here, on the outputs_changed broadcast and on every WS reconnect,
// so a remap from any client (this window's own modal included) reaches every
// strip's picker; the modal owns its own draft of the map and is not the
// thing this depends on. Devices too: the pickers list them (D29), and the
// server's `bound` for a device-named target follows the same enumeration.
async function refreshOutputs() {
  try {
    outputMap.value = await server.fetchOutputs();
  } catch { /* offline; the next reconnect or outputs_changed retries */ }
  try { await server.fetchDevices(); } catch { /* same */ }
}

const unsubDocPatch = server.onDocPatch((payload: any) => {
  if (payload?.op === 'outputs_changed') void refreshOutputs();
});
const unsubReconnected = server.onReconnected(() => { void refreshOutputs(); });
onBeforeUnmount(() => {
  unsubDocPatch();
  unsubReconnected();
  endDrag();
});

onMounted(async () => {
  await server.fetchBuses();
  await refreshOutputs();
});

// Every mutation below goes through this after the server has taken it.
//
// The mixer was the only editing surface in the app that never asked for a
// save. The playlist, the properties panel, the cart wall and the keyboard
// pane all call saveProject(); this panel did not even import useProject. So a
// bus rename, colour, fade, route, width or DSP change lived in the server's
// in-memory document and reached disk only if some UNRELATED edit happened to
// trigger a save afterwards and carry it along. Rename a bus and close the
// project and the name was simply gone; rename one, then touch a cue, and both
// survived — which is exactly the "sometimes it persists" this looked like.
//
// saveProject() is debounced and honours the autosave setting, so this is the
// same contract every other surface has: with autosave on it coalesces (a
// fader drag patches continuously and still costs one write), and with it off
// it marks the project unsaved instead of writing. Buses are not sent in
// buildDocumentSnapshot() — they are the server's copy, kept across a save by
// busSchema (D11) — so this asks the server to persist what it already holds
// rather than pushing a client-side list back over it.
const { saveProject } = useProject();
function persist() { void saveProject(); }

async function onPatch(id: string, patch: Partial<Bus>) {
  await server.patchBus(id, patch);
  persist();
}
async function onDelete(id: string) {
  // A role holder cannot be deleted (D24); the menu already says so and
  // disables the item, and the server 409s regardless.
  const b = buses.value.find(x => x.id === id);
  if (!b || b.master || b.preview) return;
  await server.deleteBus(id);
  persist();
  if (selectedId.value === id) selectedId.value = '';
  // Deleting the channel you are looking at drops you back to the rail rather
  // than leaving the view pointed at something that no longer exists.
  if (detailsId.value === id) detailsId.value = '';
}
async function onSetRole(id: string, role: 'master' | 'preview') {
  // Only on success: a refused role change altered nothing, so there is
  // nothing to write.
  try { await server.setBusRole(id, role); persist(); }
  catch { /* refused; the list refetches on the next broadcast */ }
}
async function addBus() {
  const id = await server.createBus({ name: t('mixer.newBusName'), width: 2 });
  persist();
  selectedId.value = id;
  // Back to the rail, where the new strip actually is.
  detailsId.value = '';
}

// ---- Rail drag-reorder ----------------------------------------------------
// A pointer drag from a strip's grip. The strip reports the grab; the rail
// owns the gesture, since where a drop lands is a question about every
// strip's position, not the one being moved. The marker is the only visual
// — strips do not shuffle live, because the server owns the order and the
// rail re-sorts from its broadcast after the PATCH. Nothing here is state
// another client could see.
const railEl = ref<HTMLElement | null>(null);
const drag = ref<{ id: string; dropIndex: number } | null>(null);
const dropMarkerLeft = ref<number | null>(null);

function railStripEls(): HTMLElement[] {
  return Array.from(railEl.value?.querySelectorAll<HTMLElement>(':scope > .strip') ?? []);
}

function onDragStart(id: string, e: PointerEvent) {
  drag.value = { id, dropIndex: railBuses.value.findIndex(b => b.id === id) };
  // Capture on the grip element so the move/up keep arriving even when the
  // pointer leaves it — or the window.
  try { (e.target as HTMLElement).setPointerCapture?.(e.pointerId); } catch { /* not capturable */ }
  window.addEventListener('pointermove', onDragMove);
  window.addEventListener('pointerup', onDragEnd);
  window.addEventListener('pointercancel', endDrag);
  updateDrop(e.clientX);
}

// The insertion index is the count of strips whose centre the pointer has
// passed; the marker sits at that strip's left edge, or past the last one.
function updateDrop(clientX: number) {
  if (!drag.value) return;
  const els = railStripEls();
  let idx = els.length;
  for (let i = 0; i < els.length; i++) {
    const r = els[i]!.getBoundingClientRect();
    if (clientX < r.left + r.width / 2) { idx = i; break; }
  }
  drag.value.dropIndex = idx;
  const rail = railEl.value;
  if (!rail) { dropMarkerLeft.value = null; return; }
  if (els.length === 0) { dropMarkerLeft.value = null; return; }
  // offsetLeft is relative to the rail (it is positioned), and scrolls with
  // the strips, so the marker stays beside the strip it marks while the rail
  // is scrolled.
  if (idx < els.length) {
    dropMarkerLeft.value = els[idx]!.offsetLeft - 2;
  } else {
    const last = els[els.length - 1]!;
    dropMarkerLeft.value = last.offsetLeft + last.offsetWidth;
  }
}

function onDragMove(e: PointerEvent) {
  updateDrop(e.clientX);
  // Scroll the rail when dragging against its edges, so a long rail can be
  // crossed in one gesture.
  const rail = railEl.value;
  if (rail) {
    const r = rail.getBoundingClientRect();
    if (e.clientX > r.right - 24) rail.scrollLeft += 8;
    else if (e.clientX < r.left + 24) rail.scrollLeft -= 8;
  }
}

function endDrag() {
  window.removeEventListener('pointermove', onDragMove);
  window.removeEventListener('pointerup', onDragEnd);
  window.removeEventListener('pointercancel', endDrag);
  drag.value = null;
  dropMarkerLeft.value = null;
}

async function onDragEnd() {
  const d = drag.value;
  endDrag();
  if (!d) return;
  await dropBus(d.id, d.dropIndex);
}

// Land `id` at `dropIndex` in the rail. One PATCH {order} on the moved bus
// with an integer between its new neighbours' orders is the preferred path
// (D31): the server stores it and broadcasts, and the rail re-sorts. Only
// when the neighbours are consecutive and no integer fits between them is
// the rail renumbered 0..n-1, one PATCH per bus that moves — idempotent
// whatever the server does to the order field on its side.
async function dropBus(id: string, dropIndex: number) {
  const rail = railBuses.value;
  const from = rail.findIndex(b => b.id === id);
  if (from < 0) return;
  // Dropping a strip on either side of itself is a no-op.
  if (dropIndex === from || dropIndex === from + 1) return;
  const seq = rail.filter(b => b.id !== id);
  const at  = dropIndex > from ? dropIndex - 1 : dropIndex;
  const moved = rail[from]!;
  seq.splice(at, 0, moved);
  const prev = seq[at - 1];
  const next = seq[at + 1];
  let order: number | null = null;
  if (prev && next) {
    if (next.order - prev.order >= 2) order = Math.floor((prev.order + next.order) / 2);
  } else if (prev) {
    order = prev.order + 1;
  } else if (next) {
    order = next.order - 1;
  }
  try {
    if (order !== null) {
      await server.reorderBus(id, order);
    } else {
      for (let i = 0; i < seq.length; i++) {
        if (seq[i]!.order !== i) await server.reorderBus(seq[i]!.id, i);
      }
    }
    // The rail's order is part of the show, so a drag has to survive a reopen
    // like any other edit. Inside the try: a refused reorder changed nothing.
    persist();
  } catch { /* refused or offline; the rail stays as the server has it */ }
}
</script>

<style scoped>
.mixer {
  display: flex;
  flex-direction: column;
  /* flex:1 + min-width:0 matter: as a lone item in the row-flex workspace the
     panel would otherwise shrink-wrap its content, leaving the rest of the
     container showing through un-themed. */
  flex: 1;
  min-width: 0;
  height: 100%;
  background: var(--color-background);
  overflow: hidden;
  /* Named container for the header's label-collapsing query (MixerActions.vue):
     the docked side pane can be ~220px wide while the viewport is not, so the
     query has to be against the mixer's own width. inline-size containment
     costs nothing here — flex:1 + min-width:0 already stop the content
     dictating the width. */
  container: mixer / inline-size;
}

/* Copied from .playlist-header / .cart-header on purpose — same padding,
   height and border so the three views' top bars line up. */
.mixer-header {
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
.mixer-header h2 {
  font-size: 18px;
  font-weight: 600;
  white-space: nowrap;
}
/* The action group itself is MixerActions; this only stops it wrapping under
   the title when the docked pane is narrow — the container query in
   MixerActions.vue drops the labels instead. */
.mixer-header-right { display: flex; align-items: center; flex: 0 0 auto; }
/* At its narrowest the docked pane gives the title up before any control —
   the workspace bar and the strips already say this is the mixer. */
@container mixer (max-width: 400px) {
  .mixer-header { padding: 0 var(--spacing-sm); justify-content: flex-end; }
  .mixer-header h2 { display: none; }
}
.mixer-header-actions { flex: 0 0 auto; }

.mixer__body { display: flex; flex: 1; min-height: 0; min-width: 0; }

/* Phone: the rows scroll; Preview and Master stay put below them, so the
   house level is always one thumb away. */
.mixer__phone { display: flex; flex-direction: column; flex: 1; min-height: 0; }
.mixer__phonelist {
  flex: 1 1 auto;
  min-height: 0;
  overflow-y: auto;
  overscroll-behavior: contain;
  -webkit-overflow-scrolling: touch;
}
.mixer__phonepinned {
  flex: none;
  border-top: 2px solid var(--color-border, #444);
  max-height: 60%;
  overflow-y: auto;
}
.mixer__strips {
  /* Positioned so the drop marker's offsetLeft is measured against it. */
  position: relative;
  display: flex;
  gap: var(--spacing-xs);
  padding: var(--spacing-sm);
  /* min-width:0 is what actually lets this scroll: without it the flex item
     refuses to shrink below its content and the strips squash instead. */
  flex: 1;
  min-width: 0;
  /* min-height:0 completes the chain that lets a strip's fader shrink with the
     pane instead of the strips overflowing. */
  min-height: 0;
  overflow-x: auto;
  align-items: stretch;
}
.mixer__empty {
  align-self: center;
  color: var(--color-text-disabled);
  font-size: 12px;
}
/* The live insertion marker: a bar in the gap the drop will land in. */
.mixer__dropmark {
  position: absolute;
  top: var(--spacing-sm);
  bottom: var(--spacing-sm);
  width: 3px;
  border-radius: 2px;
  background: var(--color-accent);
  pointer-events: none;
}

/* The pinned strips are just strips in a divider; the padding matches
   .mixer__strips so their rows sit at exactly the same heights as the rail's. */
.mixer__master {
  display: flex;
  gap: var(--spacing-xs);
  flex: 0 0 auto;
  min-height: 0;
  padding: var(--spacing-sm);
  border-left: 1px solid var(--color-border);
  background: var(--color-surface);
}
</style>
