<template>
  <div class="settings-pane conn-pane">
    <h3 class="settings-pane-title">
      {{ t('settings.sectionConnections') }}
      <SettingsScope scope="show" />
    </h3>
    <p class="settings-pane-intro">{{ t('events.connections.intro') }}</p>

    <p v-if="!currentProject" class="settings-help">{{ t('events.connections.noProject') }}</p>
    <p v-else-if="pluginsStatus === 'unsupported'" class="settings-help">{{ t('events.unsupported') }}</p>

    <template v-else>
      <p v-if="saveError" class="conn-error">{{ saveError }}</p>

      <section class="conn-list">
        <p v-if="connections.length === 0" class="settings-help">{{ t('events.connections.empty') }}</p>

        <div
          v-for="c in connections"
          :key="c.id"
          class="conn-row"
          :class="{ 'conn-row--disabled': c.enabled === false, 'conn-row--editing': draft?.id === c.id }"
        >
          <div class="conn-row-head">
            <input
              type="checkbox"
              class="conn-toggle"
              :checked="c.enabled !== false"
              :disabled="saving"
              :title="t('events.connections.enabled')"
              :aria-label="t('events.connections.enabledFor', { name: c.name })"
              @change="setEnabled(c, ($event.target as HTMLInputElement).checked)"
            />
            <span class="material-symbols-rounded conn-icon" aria-hidden="true">{{ pluginOf(c.plugin)?.icon || 'extension' }}</span>
            <span class="conn-text">
              <span class="conn-name">
                {{ c.name }}
                <span v-if="c.remote" class="conn-badge" :title="t('events.connections.remote')">
                  <span class="material-symbols-rounded" aria-hidden="true">settings_remote</span>{{ t('events.connections.remoteBadge') }}
                </span>
              </span>
              <span class="conn-meta">
                {{ pluginOf(c.plugin)?.label ?? t('events.connections.unknownPlugin', { plugin: c.plugin }) }}
                · {{ usage.get(c.id) ? t('events.connections.usage', { count: usage.get(c.id)! }) : t('events.connections.unused') }}
              </span>
              <!-- The device is there but won't take the credentials, or this
                   machine can't open the ones the show brought (F-23). -->
              <span v-if="c.auth" class="conn-auth" role="status">
                <span class="material-symbols-rounded" aria-hidden="true">lock</span>
                {{ c.auth === 'rejected' ? t('events.connections.authRejected') : t('events.connections.authMissing') }}
              </span>
            </span>
            <Btn v-if="c.auth" icon="key" :text="t('events.connections.signIn')" :disabled="saving" @click="startEdit(c)" />
            <button type="button" class="conn-icon-btn" :title="t('events.connections.edit')"
                    :aria-label="t('events.connections.editNamed', { name: c.name })"
                    :disabled="saving" @click="startEdit(c)">
              <span class="material-symbols-rounded" aria-hidden="true">edit</span>
            </button>
            <button type="button" class="conn-icon-btn conn-icon-btn--danger" :title="t('events.connections.delete')"
                    :aria-label="t('events.connections.deleteNamed', { name: c.name })"
                    :disabled="saving" @click="confirmDeleteId = c.id">
              <span class="material-symbols-rounded" aria-hidden="true">delete</span>
            </button>
          </div>

          <!-- Inline rather than a modal: Settings is already a page over the
               show, and a dialog on top of it would be a third layer. Cancel
               first, as in the app's dialogs (F-44). -->
          <div v-if="confirmDeleteId === c.id" class="conn-confirm">
            <span>
              {{ usage.get(c.id)
                ? t('events.connections.deleteInUse', { count: usage.get(c.id)!, name: c.name })
                : t('events.connections.deleteConfirm', { name: c.name }) }}
            </span>
            <Btn icon="close" :text="t('events.connections.cancel')" @click="confirmDeleteId = null" />
            <Btn icon="delete" :text="t('events.connections.delete')" :disabled="saving" @click="deleteConnection(c)" />
          </div>
        </div>
      </section>

      <!-- Add: pick the type first, because the type decides every field. -->
      <section v-if="!draft" class="conn-add">
        <select v-model="addPluginId" class="settings-select conn-add-select" :disabled="connectablePlugins.length === 0">
          <option v-for="p in connectablePlugins" :key="p.id" :value="p.id">{{ p.label }}</option>
        </select>
        <Btn icon="add" :text="t('events.connections.add')" :disabled="!addPluginId" @click="startAdd" />
      </section>
      <p v-if="!draft && pluginsStatus === 'ok' && connectablePlugins.length === 0" class="settings-help">
        {{ t('events.noPlugins') }}
      </p>

      <!-- The editor works on a copy: nothing reaches the server (or the other
           clients) until Save, so a half-typed IP address never fires anything. -->
      <section v-if="draft" class="conn-editor">
        <h4 class="conn-editor-title">
          <span class="material-symbols-rounded">{{ draftPlugin?.icon || 'extension' }}</span>
          {{ isNew
            ? t('events.connections.newTitle', { plugin: draftPlugin?.label ?? draft.plugin })
            : t('events.connections.editTitle', { name: originalName }) }}
        </h4>
        <p v-if="draftPlugin?.description" class="settings-help">{{ draftPlugin.description }}</p>
        <!-- "Sign in" asked for while this draft has changes: it waits rather
             than throwing them away. Cancel first, as in the app's dialogs. -->
        <div v-if="pendingSignIn" class="conn-confirm conn-confirm--editor" role="status">
          <span>{{ t('events.connections.signInWaiting', { name: pendingSignIn.name }) }}</span>
          <Btn icon="close" :text="t('events.connections.signInLater')" @click="dismissSignIn" />
          <Btn icon="key" :text="t('events.connections.signInDiscard')" @click="discardForSignIn" />
        </div>
        <p v-if="draftAuth" class="conn-auth conn-auth--banner" role="status">
          <span class="material-symbols-rounded" aria-hidden="true">lock</span>
          {{ draftAuth === 'rejected' ? t('events.connections.signInRejectedHelp') : t('events.connections.signInMissingHelp') }}
        </p>

        <div class="settings-field">
          <label class="settings-label" for="conn-name">{{ t('events.connections.name') }}</label>
          <input id="conn-name" v-model="draft.name" class="settings-input" type="text" />
          <p class="settings-help">{{ t('events.connections.nameHelp') }}</p>
        </div>
        <div class="settings-field">
          <label class="settings-label settings-label--checkbox">
            <input type="checkbox" :checked="draft.enabled !== false" @change="draft.enabled = ($event.target as HTMLInputElement).checked" />
            {{ t('events.connections.enabled') }}
          </label>
          <p class="settings-help">{{ t('events.connections.enabledHelp') }}</p>
        </div>
        <!-- Remote control: what makes the Remote pane appear, and the only
             connections its buttons and faders may use. Off unless asked. -->
        <div class="settings-field">
          <label class="settings-label settings-label--checkbox">
            <input type="checkbox" :checked="draft.remote === true" @change="setDraftRemote(($event.target as HTMLInputElement).checked)" />
            {{ t('events.connections.remote') }}
          </label>
          <p class="settings-help">
            {{ draftPlugin?.levels?.length ? t('events.connections.remoteHelpLevels') : t('events.connections.remoteHelp') }}
          </p>
        </div>

        <!-- Discovery: pick a device the server can see instead of typing its address. -->
        <div v-if="draftPlugin?.discoverable" class="conn-discover">
          <Btn :icon="discovering ? 'progress_activity' : 'radar'" :text="t('events.connections.discover')"
               :disabled="discovering" @click="runDiscover" />
          <span v-if="discoverMessage" class="settings-help">{{ discoverMessage }}</span>
          <ul v-if="discovered.length" class="conn-discover-list">
            <li v-for="d in discovered" :key="d.label">
              <button type="button" class="conn-discover-item" @click="useDiscovered(d)">
                <span class="material-symbols-rounded">{{ draftPlugin.icon || 'device_hub' }}</span>
                {{ d.label }}
              </button>
            </li>
          </ul>
        </div>

        <SchemaForm
          v-if="draftPlugin && draftPlugin.connectionFields.length > 0"
          :fields="draftPlugin.connectionFields"
          :model-value="draft.config"
          :options-context="{ plugin: draft.plugin, connection: draft }"
          @update:model-value="(v: Record<string, unknown>) => { if (draft) draft.config = v; }"
        />
        <p v-else-if="draftPlugin" class="settings-help">{{ t('events.connections.noFields') }}</p>
        <p v-else class="settings-help">{{ t('events.connections.unknownPlugin', { plugin: draft.plugin }) }}</p>
        <!-- A stored credential goes only where it was given for: saving a new
             address leaves this connection, and the cues' events on it, asking
             for their credentials again (R2-01, R2-18). Said before, not after. -->
        <p v-if="dropsCredentials" class="conn-warn" role="status">
          <span class="material-symbols-rounded" aria-hidden="true">key_off</span>
          {{ t('events.connections.addressDropsCredentials') }}
        </p>

        <!-- Reusable settings: change one here and every event using it follows. -->
        <div v-if="draftPlugin && presetActions.length > 0" class="conn-presets">
          <div class="conn-presets-head">
            <h5>{{ t('events.connections.presets') }}</h5>
            <Btn icon="add" :text="t('events.connections.presetAdd')" :disabled="!!presetDraft" @click="startPresetAdd" />
          </div>
          <p class="settings-help">{{ t('events.connections.presetsHelp') }}</p>
          <ul v-if="draft.presets?.length" class="conn-preset-list">
            <li v-for="p in draft.presets" :key="p.id" class="conn-preset-row">
              <span class="material-symbols-rounded conn-icon">bookmark</span>
              <span class="conn-text">
                <span class="conn-name">{{ p.name }}</span>
                <span class="conn-meta">
                  {{ presetSummary(p) }} ·
                  {{ presetCounts.get(p.id) ? t('events.connections.usage', { count: presetCounts.get(p.id)! }) : t('events.connections.unused') }}
                </span>
              </span>
              <button type="button" class="conn-icon-btn" :title="t('events.connections.edit')"
                      :aria-label="t('events.connections.editNamed', { name: p.name })"
                      :disabled="!!presetDraft" @click="startPresetEdit(p)">
                <span class="material-symbols-rounded" aria-hidden="true">edit</span>
              </button>
              <button type="button" class="conn-icon-btn conn-icon-btn--danger" :title="t('events.connections.presetDelete')"
                      :aria-label="t('events.connections.deleteNamed', { name: p.name })"
                      :disabled="!!presetDraft" @click="removePreset(p)">
                <span class="material-symbols-rounded" aria-hidden="true">delete</span>
              </button>
            </li>
          </ul>
          <div v-if="presetDraft" class="conn-preset-editor">
            <div class="settings-field">
              <label class="settings-label" for="conn-preset-name">{{ t('events.connections.presetName') }}</label>
              <input id="conn-preset-name" v-model="presetDraft.name" class="settings-input" type="text" />
            </div>
            <div class="settings-field">
              <label class="settings-label" for="conn-preset-action">{{ t('events.action') }}</label>
              <select id="conn-preset-action" :value="presetDraft.action" class="settings-select"
                      @change="setPresetAction(($event.target as HTMLSelectElement).value)">
                <option v-for="a in presetActions" :key="a.id" :value="a.id">{{ a.label }}</option>
              </select>
            </div>
            <SchemaForm
              v-if="presetDraftAction && presetDraftAction.fields.length > 0"
              :fields="presetDraftAction.fields"
              :model-value="presetDraft.options"
              :options-context="{ plugin: draft.plugin, connection: draft }"
              @update:model-value="(v: Record<string, unknown>) => { if (presetDraft) presetDraft.options = v; }"
            />
            <div class="conn-editor-actions">
              <Btn icon="close" :text="t('events.connections.cancel')" @click="presetDraft = null" />
              <Btn icon="check" :text="t('events.connections.presetDone')" :disabled="!presetDraft.name.trim()" @click="commitPreset" />
            </div>
          </div>
        </div>

        <!-- Test against the draft, before saving: the point is to find out
             the address is wrong while you are still looking at it. -->
        <div v-if="draftPlugin && draftPlugin.actions.length > 0" class="conn-test">
          <div class="settings-field">
            <label class="settings-label" for="conn-test-action">{{ t('events.connections.testWith') }}</label>
            <select id="conn-test-action" v-model="testActionId" class="settings-select">
              <option v-for="a in draftPlugin.actions" :key="a.id" :value="a.id">{{ a.label }}</option>
            </select>
          </div>
          <SchemaForm
            v-if="testAction && testAction.fields.length > 0"
            :fields="testAction.fields"
            :model-value="testOptions"
            :options-context="{ plugin: draft.plugin, connection: draft }"
            @update:model-value="(v: Record<string, unknown>) => { testOptions = v; }"
          />
          <div class="conn-test-run">
            <Btn
              :icon="testing ? 'progress_activity' : 'send'"
              :text="testing ? t('events.testing') : t('events.test')"
              :disabled="testing || !testAction"
              @click="runTest"
            />
            <Btn v-if="testing" icon="close" :text="t('events.connections.cancel')" @click="cancelTest" />
            <span v-if="testResult" class="conn-result" :class="testResult.ok ? 'ok' : 'error'">
              {{ testResult.ok ? t('events.testOk') : t('events.testFailed', { error: testResult.error || '?' }) }}
            </span>
          </div>
        </div>

        <div class="conn-editor-actions">
          <Btn icon="close" :text="t('events.connections.cancel')" :disabled="saving" @click="cancelDraft" />
          <Btn icon="check" :text="t('events.connections.save')" :disabled="saving || !draft.name.trim() || !!presetDraft" @click="saveDraft" />
        </div>
      </section>
    </template>
  </div>
</template>

<script setup lang="ts">
// Settings > Connections (#84): the show's event destinations. Project-scoped
// like the Project pane: the list is part of the show file, so it travels
// with the show to the next venue (where only the addresses need changing).
// Every change is a whole-list PUT; the server broadcasts it to every client.
import { v4 as uuidv4 } from 'uuid';
import type { DiscoveredDevice, EventConnection, EventPreset } from '~/types/events';
import { defaultsFor, eventActions, findAction, findPlugin, fillDefaults, formatSummary } from '~/utils/events';
import { SECRET_MASK, normaliseBaseUrl } from '~/utils/secretHeaders';
import Btn from './Btn.vue';
import SchemaForm from './SchemaForm.vue';
import SettingsScope from './SettingsScope.vue';

const { t } = useLocalization();
const { currentProject } = useProject();
const {
  plugins, pluginsStatus, connections,
  refreshPlugins, saveConnections, testEvent, connectionUsage, discover,
  presetUsage, detachPresetEvents,
} = useEvents();

onMounted(() => { void refreshPlugins(); });

const pluginOf = (id: string) => findPlugin(plugins.value, id);
const connectablePlugins = computed(() => plugins.value.filter(p => p.needsConnection));
const usage = computed(() => connectionUsage());

const addPluginId = ref('');
watch(connectablePlugins, (list) => {
  if (!list.some(p => p.id === addPluginId.value)) addPluginId.value = list[0]?.id ?? '';
}, { immediate: true });

const saving = ref(false);
const saveError = ref('');
const confirmDeleteId = ref<string | null>(null);

async function commit(list: EventConnection[]): Promise<boolean> {
  saving.value = true;
  saveError.value = '';
  try {
    await saveConnections(list);
    return true;
  } catch (e: any) {
    saveError.value = t('events.connections.saveFailed', { error: e?.message ?? String(e) });
    return false;
  } finally {
    saving.value = false;
  }
}

function setEnabled(c: EventConnection, on: boolean) {
  void commit(connections.value.map(x => (x.id === c.id ? { ...x, enabled: on } : x)));
}

async function deleteConnection(c: EventConnection) {
  const ok = await commit(connections.value.filter(x => x.id !== c.id));
  if (!ok) return;
  // Its events keep their settings, ready for another connection. Only once
  // the server has taken the delete: a refused one leaves both as they were
  // (F-34).
  if (c.presets?.length) detachPresetEvents(c.id, c.presets);
  confirmDeleteId.value = null;
  if (draft.value?.id === c.id) cancelDraft();
}

// ---- editing ---------------------------------------------------------------
const draft = ref<EventConnection | null>(null);
const isNew = ref(false);
const originalName = ref('');
// The draft as it opened, to tell later whether it has changes (draftChanged).
let draftBaseline = '';
const draftPlugin = computed(() => (draft.value ? pluginOf(draft.value.plugin) : null));

// Saving this draft moves a connection that holds stored credentials (its
// own, its presets', or its cues' events') to another address: they don't go
// with it (R2-01), and the operator should know before pressing Save.
const dropsCredentials = computed((): boolean => {
  const d = draft.value;
  if (!d || isNew.value || d.plugin !== 'http') return false;
  const stored = connections.value.find(c => c.id === d.id);
  if (!stored) return false;
  if (normaliseBaseUrl((stored.config as any)?.baseUrl) === normaliseBaseUrl((d.config as any)?.baseUrl)) return false;
  const masked = (h: unknown) => typeof h === 'string' && h.includes(SECRET_MASK);
  if (masked((stored.config as any)?.headers)) return true;
  if ((stored.presets ?? []).some(p => masked((p.options as any)?.headers))) return true;
  let found = false;
  const walk = (items: any[] | undefined) => {
    for (const it of items ?? []) {
      if (found) return;
      if (Array.isArray(it?.events) &&
          it.events.some((ev: any) => ev?.connectionId === d.id && masked(ev?.options?.headers))) found = true;
      if (Array.isArray(it?.children)) walk(it.children);
    }
  };
  walk(currentProject.value?.items as any[]);
  walk(currentProject.value?.cartOnlyItems as any[]);
  return found;
});

function startAdd() {
  const plugin = pluginOf(addPluginId.value);
  if (!plugin) return;
  const n = connections.value.filter(c => c.plugin === plugin.id).length + 1;
  draft.value = {
    id: uuidv4(),
    name: t('events.connections.defaultName', { plugin: plugin.label, n }),
    plugin: plugin.id,
    enabled: true,
    config: defaultsFor(plugin.connectionFields),
  };
  draftBaseline = JSON.stringify(draft.value);
  isNew.value = true;
  originalName.value = '';
  presetDraft.value = null;
  discovered.value = [];
  discoverMessage.value = '';
  confirmDeleteId.value = null;
  void nextTick(resetTest);
}

// ---- discovery ----------------------------------------------------------------
const discovering = ref(false);
const discovered = ref<DiscoveredDevice[]>([]);
const discoverMessage = ref('');

async function runDiscover() {
  if (!draft.value) return;
  discovering.value = true;
  discoverMessage.value = '';
  discovered.value = [];
  try {
    discovered.value = await discover(draft.value.plugin);
    if (!discovered.value.length) discoverMessage.value = t('events.connections.discoverNone');
  } catch (e: any) {
    discoverMessage.value = t('events.connections.discoverFailed', { error: e?.message ?? String(e) });
  } finally {
    discovering.value = false;
  }
}

// Fill the draft from a found device. The name follows the device only while
// it is still the one we made up; a name the operator typed is theirs.
function useDiscovered(d: DiscoveredDevice) {
  if (!draft.value) return;
  draft.value.config = { ...draft.value.config, ...d.config };
  if (d.name && (isNew.value || !draft.value.name.trim())) draft.value.name = d.name;
  discovered.value = [];
  discoverMessage.value = t('events.connections.discoverUsed', { device: d.label });
}

function startEdit(c: EventConnection) {
  const copy: EventConnection = JSON.parse(JSON.stringify(c));
  delete copy.auth;
  // Fields a newer schema added since this connection was made show their
  // defaults rather than blank.
  copy.config = fillDefaults(pluginOf(c.plugin)?.connectionFields, copy.config);
  draft.value = copy;
  draftBaseline = JSON.stringify(copy);
  isNew.value = false;
  originalName.value = c.name;
  presetDraft.value = null;
  confirmDeleteId.value = null;
  void nextTick(resetTest);
}

// Stored only when on, so a show without Remote keeps its old shape.
function setDraftRemote(on: boolean) {
  if (!draft.value) return;
  if (on) draft.value.remote = true;
  else delete draft.value.remote;
}

function cancelDraft() {
  cancelTest();
  draft.value = null;
  presetDraft.value = null;
  discovered.value = [];
  discoverMessage.value = '';
  testResult.value = null;
}

async function saveDraft() {
  const d = draft.value;
  if (!d || !d.name.trim()) return;
  const next: EventConnection = { ...JSON.parse(JSON.stringify(d)), name: d.name.trim() };
  delete next.auth;   // the server's, never sent back
  // Events on a preset removed here keep what it was set to, once the
  // server has taken the save (F-34).
  const removed = (connections.value.find(c => c.id === d.id)?.presets ?? [])
    .filter(p => !(next.presets ?? []).some(n => n.id === p.id));
  const list = connections.value.some(c => c.id === d.id)
    ? connections.value.map(c => (c.id === d.id ? next : c))
    // Another client may have deleted the one being edited meanwhile; saving
    // puts it back rather than losing what was typed.
    : [...connections.value, next];
  if (await commit(list)) {
    if (removed.length) detachPresetEvents(d.id, removed);
    cancelDraft();
  }
}

// The connection being edited needs a sign-in (from the server's live list,
// so it clears as soon as the new credentials are accepted).
const draftAuth = computed(() =>
  draft.value ? connections.value.find(c => c.id === draft.value!.id)?.auth ?? null : null);

// ---- presets ----------------------------------------------------------------
// Edited on the draft, so they save, or cancel, with the rest of the connection.
const presetDraft = ref<EventPreset | null>(null);
const presetActions = computed(() => eventActions(draftPlugin.value));
const presetDraftAction = computed(() => findAction(draftPlugin.value, presetDraft.value?.action));
const presetCounts = computed(() => presetUsage());
const presetSummary = (p: EventPreset) => {
  const action = findAction(draftPlugin.value, p.action);
  return formatSummary(action, p.options) || action?.label || p.action;
};

function startPresetAdd() {
  const action = presetActions.value[0];
  if (!action) return;
  presetDraft.value = { id: uuidv4(), name: '', action: action.id, options: defaultsFor(action.fields) };
}

function startPresetEdit(p: EventPreset) {
  const copy: EventPreset = JSON.parse(JSON.stringify(p));
  copy.options = fillDefaults(findAction(draftPlugin.value, p.action)?.fields, copy.options);
  presetDraft.value = copy;
}

function setPresetAction(actionId: string) {
  if (!presetDraft.value) return;
  presetDraft.value.action = actionId;
  presetDraft.value.options = defaultsFor(findAction(draftPlugin.value, actionId)?.fields);
}

function commitPreset() {
  const p = presetDraft.value;
  if (!p || !draft.value || !p.name.trim()) return;
  const clean: EventPreset = { ...JSON.parse(JSON.stringify(p)), name: p.name.trim() };
  const list = draft.value.presets ?? [];
  draft.value.presets = list.some(x => x.id === clean.id)
    ? list.map(x => (x.id === clean.id ? clean : x))
    : [...list, clean];
  presetDraft.value = null;
}

function removePreset(p: EventPreset) {
  if (draft.value) draft.value.presets = (draft.value.presets ?? []).filter(x => x.id !== p.id);
}

// ---- test ------------------------------------------------------------------
const testActionId = ref('');
const testOptions = ref<Record<string, unknown>>({});
const testing = ref(false);
let testAbort: AbortController | null = null;
const testResult = ref<{ ok: boolean; error?: string } | null>(null);
const testAction = computed(() => findAction(draftPlugin.value, testActionId.value));

watch(draftPlugin, (p) => {
  if (!p) return;
  // A test-only action (a harmless check) first: testing a connection must
  // not recall a snapshot or move a fader because it happens to be listed first.
  if (!p.actions.some(a => a.id === testActionId.value))
    testActionId.value = (p.actions.find(a => a.testOnly) ?? p.actions[0])?.id ?? '';
}, { immediate: true });
// A fresh draft (or another action) starts the test form from its defaults;
// the watch alone would miss a new draft that lands on the same action.
function resetTest() {
  cancelTest();
  testOptions.value = defaultsFor(testAction.value?.fields);
  testResult.value = null;
}
watch(testAction, resetTest, { immediate: true });

// Stop waiting for a device that doesn't answer; what comes back later is
// about a test nobody is looking at any more.
function cancelTest() {
  testAbort?.abort();
  testAbort = null;
  testing.value = false;
}
onBeforeUnmount(cancelTest);

async function runTest() {
  const d = draft.value;
  if (!d || !testAction.value) return;
  const abort = testAbort = new AbortController();
  testing.value = true;
  testResult.value = null;
  try {
    const result = await testEvent(
      { plugin: d.plugin, action: testAction.value.id, options: testOptions.value, connectionId: d.id },
      { connection: d, signal: abort.signal },
    );
    if (testAbort === abort) testResult.value = result;
  } finally {
    if (testAbort === abort) cancelTest();
  }
}

// ---- sign-in requests -----------------------------------------------------------
// "Sign in" from the notice elsewhere in the app opens that connection here.
// Last in the file because its watcher runs at once and opens the editor,
// which needs everything above it to exist already.
const signInRequest = useState<string | null>('connections.signIn', () => null);

// Whether the draft holds anything to lose: changed since it opened, or a
// preset half edited inside it.
const draftChanged = () =>
  !!draft.value && (!!presetDraft.value || JSON.stringify(draft.value) !== draftBaseline);

watch([signInRequest, connections, draft], ([id]) => {
  if (!id) return;
  const c = connections.value.find(x => x.id === id);
  if (!c) return;
  // Already open on that connection: this editor is where to sign in.
  if (draft.value?.id === id) { signInRequest.value = null; return; }
  // Changes to another connection aren't thrown away unasked: the request
  // waits (pendingSignIn) until they are saved or cancelled, which comes
  // back here with no draft.
  if (draftChanged()) return;
  signInRequest.value = null;
  startEdit(c);
}, { immediate: true });

const pendingSignIn = computed(() => {
  const id = signInRequest.value;
  if (!id || !draft.value || draft.value.id === id || !draftChanged()) return null;
  return connections.value.find(c => c.id === id) ?? null;
});

// "Not now": the row's own Sign in button is still there for later.
function dismissSignIn() {
  signInRequest.value = null;
}

function discardForSignIn() {
  const c = pendingSignIn.value;
  signInRequest.value = null;
  if (c) startEdit(c);
}
</script>

<style scoped>
.conn-warn {
  display: flex; align-items: flex-start; gap: 6px; margin: var(--spacing-sm) 0;
  font-size: 12px; color: var(--color-warning);
}
.conn-warn .material-symbols-rounded { font-size: 16px; }
.conn-discover { display: flex; flex-wrap: wrap; align-items: center; gap: var(--spacing-sm); margin: var(--spacing-sm) 0; }
.conn-discover-list { list-style: none; margin: 0; padding: 0; width: 100%; display: flex; flex-direction: column; gap: 4px; }
.conn-discover-item {
  display: flex; align-items: center; gap: 6px; width: 100%; text-align: left;
  padding: 6px 10px; border: 1px solid var(--color-border); border-radius: 6px;
  background: var(--color-surface); color: var(--color-text); cursor: pointer;
}
.conn-discover-item:hover { background: var(--color-surface-hover); }
.conn-discover-item .material-symbols-rounded { font-size: 18px; }

.conn-error {
  margin: 0;
  font-size: 13px;
  color: #e53e3e;
}

.conn-list {
  display: flex;
  flex-direction: column;
  border: 1px solid var(--color-border);
  border-radius: 6px;
  background: var(--color-surface);
  overflow: hidden;

  &:has(> .settings-help:only-child) {
    padding: 12px;
  }
}

.conn-row {
  display: flex;
  flex-direction: column;
  border-bottom: 1px solid var(--color-border);

  &:last-child {
    border-bottom: none;
  }
}

.conn-row--editing {
  box-shadow: inset 3px 0 0 var(--color-accent);
}

.conn-row--disabled .conn-text,
.conn-row--disabled .conn-icon {
  opacity: 0.5;
}

.conn-row-head {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 8px 12px;
}

.conn-toggle {
  width: 16px;
  height: 16px;
  accent-color: var(--color-accent);
  cursor: pointer;
}

.conn-icon {
  font-size: 20px;
  color: var(--color-text-secondary);
}

.conn-text {
  flex: 1;
  min-width: 0;
  display: flex;
  flex-direction: column;
}

.conn-name {
  font-size: 14px;
  color: var(--color-text-primary);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.conn-meta {
  font-size: 12px;
  color: var(--color-text-secondary);
}

.conn-auth {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  font-size: 12px;
  color: var(--color-warning);
}
.conn-auth .material-symbols-rounded {
  font-size: 14px;
}
.conn-auth--banner {
  margin: 0;
  padding: 8px 10px;
  border: 1px solid var(--color-warning);
  border-radius: 6px;
  font-size: 13px;
}

.conn-icon-btn {
  display: flex;
  align-items: center;
  justify-content: center;
  width: 30px;
  height: 30px;
  background: none;
  border: 1px solid transparent;
  border-radius: 6px;
  color: var(--color-text-secondary);
  cursor: pointer;

  .material-symbols-rounded {
    font-size: 18px;
  }

  &:hover:not(:disabled) {
    color: var(--color-text-primary);
    background: var(--color-surface-hover);
  }

  &:disabled {
    opacity: 0.4;
    cursor: not-allowed;
  }
}

.conn-icon-btn--danger:hover:not(:disabled) {
  color: var(--color-danger, #e53e3e);
}

.conn-confirm {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 8px;
  padding: 8px 12px 10px 38px;
  font-size: 13px;
  color: var(--color-text-primary);

  > span {
    flex: 1 1 240px;
  }
}
/* In the editor there's no row icon to line up under. */
.conn-confirm--editor {
  padding: 8px 0;
}

.conn-add {
  display: flex;
  gap: 8px;
  align-items: center;
}

.conn-add-select {
  flex: 0 1 240px;
}

.conn-editor {
  display: flex;
  flex-direction: column;
  gap: 14px;
  padding: 16px;
  border: 1px solid var(--color-border);
  border-radius: 6px;
  background: var(--color-surface);
}

.conn-editor-title {
  display: flex;
  align-items: center;
  gap: 8px;
  margin: 0;
  font-size: 15px;
  font-weight: 600;
  color: var(--color-text-primary);

  .material-symbols-rounded {
    font-size: 20px;
  }
}

.conn-presets {
  display: flex;
  flex-direction: column;
  gap: 10px;
  padding-top: 12px;
  border-top: 1px solid var(--color-border);
}

.conn-presets-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 8px;

  h5 {
    margin: 0;
    font-size: 14px;
    font-weight: 600;
    color: var(--color-text-primary);
  }
}

.conn-preset-list {
  list-style: none;
  margin: 0;
  padding: 0;
  border: 1px solid var(--color-border);
  border-radius: 6px;
  overflow: hidden;
}

.conn-preset-row {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 6px 10px;
  border-bottom: 1px solid var(--color-border);

  &:last-child {
    border-bottom: none;
  }
}

.conn-preset-editor {
  display: flex;
  flex-direction: column;
  gap: 12px;
  padding: 12px;
  border: 1px solid var(--color-border);
  border-radius: 6px;
}

.conn-test {
  display: flex;
  flex-direction: column;
  gap: 10px;
  padding-top: 12px;
  border-top: 1px solid var(--color-border);
}

.conn-test-run {
  display: flex;
  align-items: center;
  gap: 10px;
}

.conn-result {
  font-size: 13px;

  &.ok { color: var(--color-success); }
  &.error { color: #e53e3e; }
}

.conn-editor-actions {
  display: flex;
  gap: 8px;
}
.conn-badge {
  display: inline-flex;
  align-items: center;
  gap: 2px;
  margin-left: 6px;
  padding: 0 6px;
  border-radius: 999px;
  font-size: 11px;
  font-weight: 600;
  vertical-align: middle;
  color: var(--color-accent);
  background: color-mix(in srgb, var(--color-accent) 14%, transparent);
}
.conn-badge .material-symbols-rounded { font-size: 14px; }
</style>
