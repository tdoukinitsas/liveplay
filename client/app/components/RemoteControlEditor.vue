<template>
  <!--
    One control's settings, while arranging the Remote pane. A sheet from the
    bottom on a phone, a panel on the right where the pane is wide. It works
    on a copy: nothing reaches the server, or the other operators' screens,
    until Save.

    A button's steps use the same forms as a cue's events, read from the
    plugin's schema, on the connections switched on for Remote control. A
    credential is never asked for here: it belongs on the connection (or its
    preset) in Settings, so the layout never carries one.
  -->
  <section class="rce" role="dialog" :aria-label="title" @keydown.esc.stop="emit('close')">
    <header class="rce-head">
      <span class="material-symbols-rounded" aria-hidden="true">{{ kindIcon }}</span>
      <h3>{{ title }}</h3>
      <button type="button" class="rce-icon-btn" :title="t('remote.editor.close')" :aria-label="t('remote.editor.close')"
              @click="emit('close')">
        <span class="material-symbols-rounded" aria-hidden="true">close</span>
      </button>
    </header>

    <div class="rce-body">
      <div class="rce-field">
        <label class="rce-label" :for="`${uid}-label`">{{ t('remote.editor.label') }}</label>
        <input :id="`${uid}-label`" v-model="draft.label" class="rce-input" type="text"
               :maxlength="limits.maxLabelBytes" autocomplete="off" />
      </div>

      <div class="rce-field">
        <span class="rce-label">{{ t('remote.editor.color') }}</span>
        <div class="rce-swatches" role="radiogroup" :aria-label="t('remote.editor.color')">
          <button type="button" class="rce-swatch rce-swatch--none" role="radio"
                  :aria-checked="!draft.color" :title="t('remote.editor.colorDefault')"
                  @click="draft.color = undefined">
            <span class="material-symbols-rounded" aria-hidden="true">format_color_reset</span>
          </button>
          <button v-for="c in SWATCHES" :key="c" type="button" class="rce-swatch" role="radio"
                  :aria-checked="draft.color?.toLowerCase() === c.toLowerCase()" :title="c" :aria-label="c"
                  :style="{ background: c }" @click="draft.color = c"></button>
          <label class="rce-swatch rce-swatch--custom" :title="t('remote.editor.colorCustom')">
            <span class="material-symbols-rounded" aria-hidden="true">colorize</span>
            <input type="color" :value="draft.color ?? '#da1e28'" :aria-label="t('remote.editor.colorCustom')"
                   @input="draft.color = ($event.target as HTMLInputElement).value" />
          </label>
        </div>
      </div>

      <div v-if="draft.kind === 'action'" class="rce-field">
        <span class="rce-label">{{ t('remote.editor.icon') }}</span>
        <div class="rce-icons" role="radiogroup" :aria-label="t('remote.editor.icon')">
          <button type="button" class="rce-icon-choice" role="radio" :aria-checked="!draft.icon"
                  :title="t('remote.editor.iconNone')" @click="draft.icon = undefined">
            <span class="material-symbols-rounded" aria-hidden="true">block</span>
          </button>
          <button v-for="i in ICONS" :key="i" type="button" class="rce-icon-choice" role="radio"
                  :aria-checked="draft.icon === i" :title="i" :aria-label="i" @click="draft.icon = i">
            <span class="material-symbols-rounded" aria-hidden="true">{{ i }}</span>
          </button>
        </div>
      </div>

      <div class="rce-row">
        <div class="rce-field">
          <span class="rce-label">{{ t('remote.editor.width') }}</span>
          <div class="rce-stepper">
            <button type="button" class="rce-icon-btn" :aria-label="t('remote.editor.narrower')"
                    :disabled="draft.w <= 1" @click="draft.w--"><span class="material-symbols-rounded">remove</span></button>
            <output>{{ draft.w }}</output>
            <button type="button" class="rce-icon-btn" :aria-label="t('remote.editor.wider')"
                    :disabled="draft.w >= columns" @click="draft.w++"><span class="material-symbols-rounded">add</span></button>
          </div>
        </div>
        <div class="rce-field">
          <span class="rce-label">{{ t('remote.editor.height') }}</span>
          <div class="rce-stepper">
            <button type="button" class="rce-icon-btn" :aria-label="t('remote.editor.shorter')"
                    :disabled="draft.h <= 1" @click="draft.h--"><span class="material-symbols-rounded">remove</span></button>
            <output>{{ draft.h }}</output>
            <button type="button" class="rce-icon-btn" :aria-label="t('remote.editor.taller')"
                    :disabled="draft.h >= limits.maxRowSpan" @click="draft.h++"><span class="material-symbols-rounded">add</span></button>
          </div>
        </div>
      </div>

      <!-- ---- A button's steps ---------------------------------------- -->
      <template v-if="draft.kind === 'action'">
        <h4 class="rce-section">{{ t('remote.editor.steps') }}</h4>
        <p class="rce-help">{{ t('remote.editor.stepsHelp') }}</p>
        <p v-if="remoteConnections.length === 0" class="rce-help">{{ t('remote.noConnections') }}</p>
        <ol class="rce-steps">
          <li v-for="(step, i) in draft.steps" :key="i" class="rce-step">
            <div class="rce-step-head">
              <span class="rce-step-n">{{ i + 1 }}</span>
              <select class="rce-input" :value="step.connectionId" :aria-label="t('remote.editor.connection')"
                      @change="setStepConnection(i, ($event.target as HTMLSelectElement).value)">
                <option v-if="!remoteConnections.some(c => c.id === step.connectionId)" :value="step.connectionId" disabled>
                  {{ t('remote.editor.connectionGone') }}
                </option>
                <option v-for="c in remoteConnections" :key="c.id" :value="c.id">{{ c.name }}</option>
              </select>
              <button type="button" class="rce-icon-btn" :title="t('remote.editor.test')" :aria-label="t('remote.editor.test')"
                      :disabled="testing === i" @click="testStep(i)">
                <span class="material-symbols-rounded" aria-hidden="true">{{ testing === i ? 'progress_activity' : 'play_arrow' }}</span>
              </button>
              <button type="button" class="rce-icon-btn" :aria-label="t('remote.editor.up')" :disabled="i === 0"
                      @click="moveStep(i, -1)"><span class="material-symbols-rounded">arrow_upward</span></button>
              <button type="button" class="rce-icon-btn" :aria-label="t('remote.editor.down')"
                      :disabled="i === draft.steps!.length - 1" @click="moveStep(i, 1)">
                <span class="material-symbols-rounded">arrow_downward</span>
              </button>
              <button type="button" class="rce-icon-btn rce-icon-btn--danger" :aria-label="t('remote.editor.removeStep')"
                      @click="draft.steps!.splice(i, 1)"><span class="material-symbols-rounded">delete</span></button>
            </div>
            <select class="rce-input" :value="stepChoice(step)" :aria-label="t('events.action')"
                    @change="setStepChoice(i, ($event.target as HTMLSelectElement).value)">
              <optgroup v-if="presetsOf(step).length" :label="t('events.connections.presets')">
                <option v-for="p in presetsOf(step)" :key="p.id" :value="`p:${p.id}`">{{ p.name }}</option>
              </optgroup>
              <optgroup :label="t('events.action')">
                <option v-for="a in actionsOf(step)" :key="a.id" :value="`a:${a.id}`">{{ a.label }}</option>
              </optgroup>
            </select>
            <SchemaForm
              v-if="!step.presetId && fieldsOf(step).length"
              :key="`${i}:${step.connectionId}:${step.action}`"
              :fields="fieldsOf(step)"
              :model-value="step.options"
              :options-context="{ plugin: pluginIdOf(step.connectionId), connectionId: step.connectionId }"
              help-as="icon"
              @update:model-value="(v: Record<string, unknown>) => { step.options = v; }"
            />
            <p v-if="tests[i]" class="rce-test" :class="{ 'rce-test--bad': !tests[i]!.ok }" role="status">
              <span class="material-symbols-rounded" aria-hidden="true">{{ tests[i]!.ok ? 'check_circle' : 'error' }}</span>
              {{ tests[i]!.ok ? t('remote.editor.testOk') : tests[i]!.error }}
            </p>
          </li>
        </ol>
        <button type="button" class="rce-btn" :disabled="remoteConnections.length === 0 || draft.steps!.length >= limits.maxSteps"
                @click="addStep">
          <span class="material-symbols-rounded" aria-hidden="true">add</span>{{ t('remote.editor.addStep') }}
        </button>
      </template>

      <!-- ---- A fader's target ------------------------------------------ -->
      <template v-else-if="draft.kind === 'level'">
        <h4 class="rce-section">{{ t('remote.editor.target') }}</h4>
        <p v-if="levelConnections.length === 0" class="rce-help">{{ t('remote.noLevelConnections') }}</p>
        <div class="rce-field">
          <label class="rce-label" :for="`${uid}-conn`">{{ t('remote.editor.connection') }}</label>
          <select :id="`${uid}-conn`" class="rce-input" :value="draft.connectionId"
                  @change="setLevelConnection(($event.target as HTMLSelectElement).value)">
            <option v-if="!levelConnections.some(c => c.id === draft.connectionId)" :value="draft.connectionId" disabled>
              {{ t('remote.editor.connectionGone') }}
            </option>
            <option v-for="c in levelConnections" :key="c.id" :value="c.id">{{ c.name }}</option>
          </select>
        </div>
        <div v-if="levelKinds.length > 1" class="rce-field">
          <label class="rce-label" :for="`${uid}-level`">{{ t('remote.editor.levelKind') }}</label>
          <select :id="`${uid}-level`" class="rce-input" :value="draft.level"
                  @change="setLevelKind(($event.target as HTMLSelectElement).value)">
            <option v-for="l in levelKinds" :key="l.id" :value="l.id">{{ l.label }}</option>
          </select>
        </div>
        <SchemaForm
          v-if="levelSchema && levelSchema.fields.length"
          :key="`${draft.connectionId}:${draft.level}`"
          :fields="levelSchema.fields"
          :model-value="draft.options"
          :options-context="{ plugin: pluginIdOf(draft.connectionId), connectionId: draft.connectionId }"
          help-as="icon"
          @update:model-value="(v: Record<string, unknown>) => { draft.options = v; }"
        />
        <p v-if="levelSchema && !levelSchema.feedback" class="rce-help">{{ t('remote.editor.noFeedback') }}</p>
      </template>
    </div>

    <footer class="rce-foot">
      <template v-if="confirmDelete">
        <span class="rce-confirm">{{ t('remote.editor.deleteConfirm') }}</span>
        <button type="button" class="rce-btn" @click="confirmDelete = false">{{ t('common.cancel') }}</button>
        <button type="button" class="rce-btn rce-btn--danger" @click="emit('delete')">
          <span class="material-symbols-rounded" aria-hidden="true">delete</span>{{ t('remote.editor.delete') }}
        </button>
      </template>
      <template v-else>
        <button type="button" class="rce-icon-btn rce-icon-btn--danger" :title="t('remote.editor.delete')"
                :aria-label="t('remote.editor.delete')" @click="confirmDelete = true">
          <span class="material-symbols-rounded" aria-hidden="true">delete</span>
        </button>
        <button type="button" class="rce-icon-btn" :title="t('remote.editor.duplicate')"
                :aria-label="t('remote.editor.duplicate')" @click="emit('duplicate')">
          <span class="material-symbols-rounded" aria-hidden="true">content_copy</span>
        </button>
        <span class="rce-spacer"></span>
        <button type="button" class="rce-btn" @click="emit('close')">{{ t('common.cancel') }}</button>
        <button type="button" class="rce-btn rce-btn--primary" @click="save">
          <span class="material-symbols-rounded" aria-hidden="true">check</span>{{ t('remote.editor.save') }}
        </button>
      </template>
    </footer>
  </section>
</template>

<script setup lang="ts">
import type { RemoteControl, RemoteLimits, RemoteStep } from '~/types/remote';
import type { FieldSchema } from '~/types/events';
import { PRESET_COLORS } from '~/types/project';
import { defaultsFor, eventActions, fillDefaults, findAction } from '~/utils/events';
import SchemaForm from './SchemaForm.vue';

const props = defineProps<{
  control: RemoteControl;
  columns: number;
  limits: RemoteLimits;
}>();
const emit = defineEmits<{
  save: [control: RemoteControl];
  delete: [];
  duplicate: [];
  close: [];
}>();

const { t } = useLocalization();
const { testEvent } = useEvents();
const { remoteConnections, levelConnections, connectionOf, pluginOf } = useRemote();
const uid = useId();

const SWATCHES = PRESET_COLORS.slice(0, 12);
// The ones a show reaches for; any Material Symbols name can be set too.
const ICONS = [
  'play_arrow', 'stop', 'pause', 'skip_next', 'replay', 'volume_off', 'volume_up', 'mic', 'mic_off',
  'campaign', 'music_note', 'lightbulb', 'theaters', 'celebration', 'record_voice_over', 'bolt',
  'star', 'flag', 'notifications', 'power_settings_new',
];

const draft = reactive<RemoteControl>(JSON.parse(JSON.stringify(props.control)));
if (draft.kind === 'action' && !Array.isArray(draft.steps)) draft.steps = [];
if (draft.kind === 'level' && !draft.options) draft.options = {};

const confirmDelete = ref(false);

const kindIcon = computed(() =>
  draft.kind === 'action' ? 'smart_button' : draft.kind === 'level' ? 'tune' : 'title');
const title = computed(() => t(draft.kind === 'action'
  ? 'remote.editor.titleButton' : draft.kind === 'level' ? 'remote.editor.titleFader' : 'remote.editor.titleLabel'));

const pluginIdOf = (connectionId: string | undefined) => connectionOf(connectionId)?.plugin ?? '';

// ---- Steps --------------------------------------------------------------
const actionsOf = (step: RemoteStep) => eventActions(pluginOf(pluginIdOf(step.connectionId)));
const presetsOf = (step: RemoteStep) => connectionOf(step.connectionId)?.presets ?? [];
const stepChoice = (step: RemoteStep) => (step.presetId ? `p:${step.presetId}` : `a:${step.action}`);
// A credential is entered on the connection, never here (see the template).
const fieldsOf = (step: RemoteStep): FieldSchema[] =>
  (findAction(pluginOf(pluginIdOf(step.connectionId)), step.action)?.fields ?? []).filter(f => f.type !== 'headers');

function setStepConnection(i: number, connectionId: string) {
  const action = eventActions(pluginOf(pluginIdOf(connectionId)))[0];
  draft.steps![i] = { connectionId, action: action?.id ?? '', options: defaultsFor(action?.fields) };
  delete tests[i];
}

function setStepChoice(i: number, choice: string) {
  const step = draft.steps![i]!;
  if (choice.startsWith('p:')) {
    const preset = presetsOf(step).find(p => p.id === choice.slice(2));
    draft.steps![i] = { connectionId: step.connectionId, action: preset?.action ?? '', presetId: choice.slice(2), options: {} };
  } else {
    const action = findAction(pluginOf(pluginIdOf(step.connectionId)), choice.slice(2));
    draft.steps![i] = { connectionId: step.connectionId, action: choice.slice(2), options: defaultsFor(action?.fields) };
  }
  delete tests[i];
}

function addStep() {
  const last = draft.steps![draft.steps!.length - 1];
  const conn = connectionOf(last?.connectionId) ?? remoteConnections.value[0];
  if (!conn) return;
  const action = eventActions(pluginOf(conn.plugin))[0];
  draft.steps!.push({ connectionId: conn.id, action: action?.id ?? '', options: defaultsFor(action?.fields) });
}

function moveStep(i: number, by: number) {
  const steps = draft.steps!;
  const j = i + by;
  if (j < 0 || j >= steps.length) return;
  [steps[i], steps[j]] = [steps[j]!, steps[i]!];
  delete tests[i];
  delete tests[j];
}

const testing = ref<number | null>(null);
const tests = reactive<Record<number, { ok: boolean; error?: string }>>({});
async function testStep(i: number) {
  const step = draft.steps![i];
  if (!step) return;
  testing.value = i;
  try {
    tests[i] = await testEvent({
      plugin: pluginIdOf(step.connectionId),
      action: step.action,
      options: step.options ?? {},
      connectionId: step.connectionId,
      ...(step.presetId ? { presetId: step.presetId } : {}),
    });
  } finally {
    testing.value = null;
  }
}

// ---- A fader's target ------------------------------------------------------
const levelKinds = computed(() => pluginOf(pluginIdOf(draft.connectionId))?.levels ?? []);
const levelSchema = computed(() => levelKinds.value.find(l => l.id === draft.level) ?? null);

function setLevelConnection(connectionId: string) {
  draft.connectionId = connectionId;
  const kinds = pluginOf(pluginIdOf(connectionId))?.levels ?? [];
  const keep = kinds.find(l => l.id === draft.level);
  const level = keep ?? kinds[0];
  draft.level = level?.id ?? '';
  // The same desk model keeps its strip; another plugin starts afresh.
  draft.options = keep ? fillDefaults(level?.fields, draft.options) : defaultsFor(level?.fields);
}

function setLevelKind(id: string) {
  draft.level = id;
  draft.options = fillDefaults(levelSchema.value?.fields, {});
}

// ---- Save ------------------------------------------------------------------
function save() {
  const out: RemoteControl = JSON.parse(JSON.stringify(draft));
  out.label = (out.label ?? '').trim();
  if (!out.color) delete out.color;
  if (!out.icon) delete out.icon;
  emit('save', out);
}
</script>

<style scoped lang="scss">
.rce {
  position: absolute;
  left: 0;
  right: 0;
  bottom: 0;
  max-height: 78%;
  z-index: 5;
  display: flex;
  flex-direction: column;
  background: var(--color-surface);
  border-top: 1px solid var(--color-border);
  border-radius: 12px 12px 0 0;
  box-shadow: 0 -8px 24px rgba(0, 0, 0, 0.35);
  padding-bottom: env(safe-area-inset-bottom);
}

// Wide enough for a side panel: the raster stays visible beside it.
@container remote-pane (min-width: 760px) {
  .rce {
    left: auto;
    top: 60px;
    width: 380px;
    max-height: none;
    border-top: none;
    border-left: 1px solid var(--color-border);
    border-radius: 0;
    box-shadow: -8px 0 24px rgba(0, 0, 0, 0.25);
  }
}

.rce-head {
  display: flex;
  align-items: center;
  gap: var(--spacing-sm);
  padding: var(--spacing-sm) var(--spacing-md);
  border-bottom: 1px solid var(--color-border);

  h3 { flex: 1; margin: 0; font-size: 15px; font-weight: 600; }
}

.rce-body {
  flex: 1 1 auto;
  overflow-y: auto;
  padding: var(--spacing-md);
  display: flex;
  flex-direction: column;
  gap: var(--spacing-md);
}

.rce-field { display: flex; flex-direction: column; gap: 6px; min-width: 0; }
.rce-row { display: flex; gap: var(--spacing-lg); flex-wrap: wrap; }
.rce-label { font-size: 12px; font-weight: 600; color: var(--color-text-secondary); }

.rce-input {
  width: 100%;
  min-height: 36px;
  box-sizing: border-box;
  padding: 6px 10px;
  border: 1px solid var(--color-border);
  border-radius: var(--border-radius-md);
  background: var(--color-background);
  color: var(--color-text-primary);
  font: inherit;
  font-size: 14px;

  &:focus { outline: none; border-color: var(--color-accent); }
}

.rce-swatches, .rce-icons { display: flex; flex-wrap: wrap; gap: 6px; }

.rce-swatch {
  position: relative;
  width: 32px;
  height: 32px;
  border-radius: 50%;
  border: 2px solid transparent;
  cursor: pointer;
  padding: 0;
  display: inline-flex;
  align-items: center;
  justify-content: center;
  color: var(--color-text-secondary);

  &[aria-checked='true'] { border-color: var(--color-text-primary); box-shadow: 0 0 0 2px var(--color-surface) inset; }
  .material-symbols-rounded { font-size: 18px; }
}

.rce-swatch--none, .rce-swatch--custom { background: var(--color-background); border-color: var(--color-border); }

.rce-swatch--custom input {
  position: absolute;
  inset: 0;
  opacity: 0;
  cursor: pointer;
}

.rce-icon-choice {
  width: 40px;
  height: 40px;
  border-radius: var(--border-radius-md);
  border: 1px solid var(--color-border);
  background: var(--color-background);
  color: var(--color-text-primary);
  cursor: pointer;
  display: inline-flex;
  align-items: center;
  justify-content: center;

  &[aria-checked='true'] { border-color: var(--color-accent); background: color-mix(in srgb, var(--color-accent) 18%, var(--color-background)); }
}

.rce-stepper {
  display: inline-flex;
  align-items: center;
  gap: 8px;

  output {
    min-width: 2ch;
    text-align: center;
    font-weight: 700;
    font-variant-numeric: tabular-nums;
    color: var(--color-text-primary);
  }
}

.rce-section { margin: var(--spacing-xs) 0 0; font-size: 13px; font-weight: 700; }
.rce-help { margin: -8px 0 0; font-size: 12px; color: var(--color-text-secondary); }

.rce-steps { margin: 0; padding: 0; list-style: none; display: flex; flex-direction: column; gap: var(--spacing-sm); }

.rce-step {
  display: flex;
  flex-direction: column;
  gap: var(--spacing-sm);
  padding: var(--spacing-sm);
  border: 1px solid var(--color-border);
  border-radius: var(--border-radius-lg);
  background: var(--color-background);
}

.rce-step-head { display: flex; align-items: center; gap: 4px; }

.rce-step-n {
  flex: 0 0 auto;
  width: 22px;
  height: 22px;
  border-radius: 50%;
  background: var(--color-accent);
  color: var(--color-on-accent, #fff);
  font-size: 12px;
  font-weight: 700;
  display: inline-flex;
  align-items: center;
  justify-content: center;
}

.rce-test {
  display: flex;
  align-items: center;
  gap: 6px;
  margin: 0;
  font-size: 12px;
  color: var(--color-success);

  &--bad { color: var(--color-danger); }
  .material-symbols-rounded { font-size: 16px; }
}

.rce-icon-btn {
  flex: 0 0 auto;
  width: 36px;
  height: 36px;
  display: inline-flex;
  align-items: center;
  justify-content: center;
  border: none;
  border-radius: var(--border-radius-md);
  background: transparent;
  color: var(--color-text-secondary);
  cursor: pointer;

  &:hover:not(:disabled) { background: var(--color-surface-hover); color: var(--color-text-primary); }
  &:disabled { opacity: 0.35; cursor: default; }
  &--danger:hover:not(:disabled) { color: var(--color-danger); }
  .material-symbols-rounded { font-size: 20px; }
}

.rce-btn {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  min-height: 36px;
  padding: 0 14px;
  border: 1px solid var(--color-border);
  border-radius: var(--border-radius-md);
  background: var(--color-background);
  color: var(--color-text-primary);
  font: inherit;
  font-size: 13px;
  font-weight: 600;
  cursor: pointer;
  align-self: flex-start;

  &:disabled { opacity: 0.45; cursor: default; }
  .material-symbols-rounded { font-size: 18px; }
}

.rce-btn--primary { background: var(--color-accent); border-color: var(--color-accent); color: var(--color-on-accent, #fff); }
.rce-btn--danger { background: var(--color-danger); border-color: var(--color-danger); color: #fff; }

.rce-foot {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacing-xs);
  padding: var(--spacing-sm) var(--spacing-md);
  border-top: 1px solid var(--color-border);
}

.rce-spacer { flex: 1; }
.rce-confirm { flex: 1; font-size: 13px; }
</style>
