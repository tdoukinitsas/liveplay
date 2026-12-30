<template>
  <!--
    One bus on the phone mixer: a row, not a strip. The name and the two
    buttons a show needs (MUTE, PFL — MONO on the preview bus) on top, the
    fader across the full width under them. Everything else a strip carries
    (processing, output, pan, menu) is a tap on the level away, and in Show
    Mode only the fine steps are: nothing on this screen reroutes the show.
  -->
  <div
    class="pmr"
    :class="{ 'pmr--muted': bus.mute, 'pmr--open': open }"
    :style="{ '--bus': bus.color || 'var(--color-accent)' }"
  >
    <div class="pmr__top">
      <span class="pmr__chip" aria-hidden="true"></span>
      <span class="pmr__name">{{ bus.name }}</span>
      <span v-if="bus.master || bus.preview" class="pmr__role">
        {{ bus.master ? t('mixer.roleMaster') : t('mixer.rolePreview') }}
      </span>
      <button
        class="pmr__level"
        :aria-expanded="open"
        :title="t('mixer.phoneFineHint')"
        @click="open = !open"
      >
        {{ formatGain(gainDb, FADER_MIN_DB) }}<small> dB</small>
        <span class="material-symbols-rounded">{{ open ? 'expand_less' : 'expand_more' }}</span>
      </button>
      <button class="pmr__btn" :class="{ 'pmr__btn--mute': bus.mute }" :aria-pressed="bus.mute" @click="onMute">
        {{ t('mixer.mute') }}
      </button>
      <button
        v-if="bus.preview"
        class="pmr__btn"
        :class="{ 'pmr__btn--mono': bus.monoCheck }"
        :aria-pressed="!!bus.monoCheck"
        :title="t('mixer.monoCheckHint')"
        @click="onMonoCheck"
      >{{ t('mixer.monoCheck') }}</button>
      <button
        v-else
        class="pmr__btn"
        :class="{ 'pmr__btn--pfl': bus.pfl }"
        :aria-pressed="!!bus.pfl"
        :title="t('mixer.pflHint')"
        @click="onPfl"
      >{{ t('mixer.pfl') }}</button>
    </div>

    <PhoneFader
      :db="gainDb"
      :min-db="FADER_MIN_DB"
      :max-db="FADER_MAX_DB"
      :mixer-id="bus.mixerId"
      :mono="bus.width < 2"
      :label="bus.name"
      @input="onFader"
      @reset="onFader(0)"
    />

    <!-- Fine control without a steady thumb: steps either side of the
         level, and back to unity. Outside Show Mode also the balance and the
         way into the channel view. -->
    <div v-if="open" class="pmr__more">
      <div class="pmr__steps">
        <button class="pmr__step" @click="nudge(-3)">−3</button>
        <button class="pmr__step" @click="nudge(-1)">−1</button>
        <button class="pmr__step" @click="nudge(-0.5)">−½</button>
        <button class="pmr__step pmr__step--unity" @click="onFader(0)">0 dB</button>
        <button class="pmr__step" @click="nudge(0.5)">+½</button>
        <button class="pmr__step" @click="nudge(1)">+1</button>
        <button class="pmr__step" @click="nudge(3)">+3</button>
      </div>
      <div v-if="!showMode" class="pmr__edit">
        <div class="pmr__pan">
          <Knob
            :value="pan"
            :min="-1"
            :max="1"
            :origin="0"
            :size="36"
            :title="bus.width >= 2 ? t('mixer.balanceHint') : t('mixer.panHint')"
            @input="onPan"
            @reset="onPan(0)"
          />
          <span>{{ panLabel }}</span>
        </div>
        <button class="pmr__channel" @click="$emit('open', bus.id)">
          <span class="material-symbols-rounded">tune</span>{{ t('mixer.editChannel') }}
        </button>
      </div>
    </div>
  </div>
</template>

<script setup lang="ts">
import { computed, onBeforeUnmount, ref, watch } from 'vue';
import type { Bus } from '~/types/project';
import PhoneFader from './PhoneFader.vue';
import Knob from './Knob.vue';
import { FADER_MIN_DB, FADER_MAX_DB } from '~/utils/meterScale';
import { formatGain, snapDb } from '~/utils/phoneFader';

const props = defineProps<{ bus: Bus; showMode: boolean }>();
const emit = defineEmits<{
  (e: 'patch', id: string, patch: Partial<Bus>): void;
  (e: 'open', id: string): void;
}>();

const { t } = useLocalization();
const server = useLiveplayServer();
const open = ref(false);

// The same contract as the desk's strip (MixerStrip.vue): the engine hears
// every move at once over a strip-only call, and the bus is persisted once
// the gesture settles, so a drag costs one document write.
const gainDb = ref(props.bus.gainDb);
let holding = false;
let settle: ReturnType<typeof setTimeout> | null = null;
watch(() => props.bus.gainDb, v => { if (!holding) gainDb.value = v; });

function onFader(db: number) {
  gainDb.value = db;
  holding = true;
  if (props.bus.mixerId) void server.setMixerGainDb(props.bus.mixerId, db).catch(() => {});
  if (settle) clearTimeout(settle);
  settle = setTimeout(() => {
    settle = null;
    holding = false;
    emit('patch', props.bus.id, { gainDb: gainDb.value });
  }, 250);
}
const nudge = (by: number) => onFader(snapDb(gainDb.value + by, FADER_MIN_DB, FADER_MAX_DB));

const pan = ref(props.bus.pan ?? 0);
let panHold = false;
let panSettle: ReturnType<typeof setTimeout> | null = null;
watch(() => props.bus.pan, v => { if (!panHold) pan.value = v ?? 0; });
function onPan(v: number) {
  pan.value = v;
  panHold = true;
  void server.setBusPan(props.bus.id, v).catch(() => {});
  if (panSettle) clearTimeout(panSettle);
  panSettle = setTimeout(() => {
    panSettle = null;
    panHold = false;
    emit('patch', props.bus.id, { pan: pan.value });
  }, 250);
}
const panLabel = computed(() => {
  const v = Math.round(pan.value * 100);
  return v === 0 ? 'C' : (v < 0 ? 'L' : 'R') + Math.abs(v);
});

function onMute() {
  const next = !props.bus.mute;
  if (props.bus.mixerId) void server.setMixerMute(props.bus.mixerId, next).catch(() => {});
  emit('patch', props.bus.id, { mute: next });
}
function onPfl() {
  void server.setBusPfl(props.bus.id, !props.bus.pfl).catch(() => {});
}
function onMonoCheck() {
  void server.setMonitorMono(!props.bus.monoCheck).catch(() => {});
}

onBeforeUnmount(() => {
  if (settle) clearTimeout(settle);
  if (panSettle) clearTimeout(panSettle);
});
</script>

<style scoped>
.pmr {
  color: var(--color-text-primary, #f4f4f4);
  padding: 8px 4px 6px 12px;
  border-left: 4px solid var(--bus);
  border-bottom: 1px solid var(--color-border, #333);
  background: var(--color-surface, #1e1e1e);
}
.pmr--muted { background: color-mix(in srgb, #da1e28 8%, var(--color-surface, #1e1e1e)); }
.pmr__top {
  display: flex;
  align-items: center;
  gap: 6px;
  padding-right: 12px;
  min-height: 40px;
}
.pmr__chip { display: none; }
.pmr__name {
  flex: 1 1 auto;
  min-width: 0;
  font-size: 16px;
  font-weight: 600;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}
.pmr__role {
  flex: none;
  font-size: 10px;
  letter-spacing: 0.06em;
  text-transform: uppercase;
  padding: 2px 6px;
  border-radius: 3px;
  background: color-mix(in srgb, var(--bus) 25%, transparent);
}
.pmr__level {
  flex: none;
  display: inline-flex;
  align-items: center;
  gap: 2px;
  min-height: 40px;
  padding: 0 4px 0 8px;
  border: 1px solid transparent;
  border-radius: 6px;
  background: transparent;
  color: inherit;
  font: 600 15px/1 var(--font-mono, ui-monospace, monospace);
  font-variant-numeric: tabular-nums;
  cursor: pointer;
  touch-action: manipulation;
}
.pmr__level small { font-size: 11px; opacity: 0.7; margin-left: 2px; }
.pmr__level .material-symbols-rounded { font-size: 18px; opacity: 0.7; }
.pmr--open .pmr__level { border-color: var(--color-border, #444); }
.pmr__btn {
  flex: none;
  min-width: 56px;
  min-height: 40px;
  padding: 0 8px;
  border-radius: 6px;
  border: 1px solid var(--color-border, #444);
  background: var(--color-background, #111);
  color: inherit;
  font-size: 13px;
  font-weight: 600;
  letter-spacing: 0.04em;
  touch-action: manipulation;
  cursor: pointer;
}
.pmr__btn--mute { background: #da1e28; border-color: #da1e28; color: #fff; }
.pmr__btn--pfl  { background: #f1c21b; border-color: #f1c21b; color: #161616; }
.pmr__btn--mono { background: #4589ff; border-color: #4589ff; color: #fff; }
.pmr__more { padding: 4px 12px 6px 0; }
.pmr__steps { display: grid; grid-template-columns: repeat(7, 1fr); gap: 4px; }
.pmr__step {
  min-height: 40px;
  border-radius: 6px;
  border: 1px solid var(--color-border, #444);
  background: var(--color-background, #111);
  color: inherit;
  font: 600 14px/1 var(--font-mono, ui-monospace, monospace);
  touch-action: manipulation;
  cursor: pointer;
}
.pmr__step--unity { font-size: 12px; }
.pmr__edit { display: flex; align-items: center; justify-content: space-between; gap: 12px; margin-top: 8px; }
.pmr__pan { display: flex; align-items: center; gap: 8px; font-size: 13px; font-variant-numeric: tabular-nums; }
.pmr__channel {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  min-height: 40px;
  padding: 0 12px;
  border-radius: 6px;
  border: 1px solid var(--color-border, #444);
  background: transparent;
  color: inherit;
  font-size: 13px;
  cursor: pointer;
}
.pmr__channel .material-symbols-rounded { font-size: 18px; }
</style>
