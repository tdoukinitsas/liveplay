<template>
  <!-- Note: NOT inside <Teleport> — Vue scoped styles don't reach teleported
       nodes, which would leave this unstyled in production builds. Same
       constraint the modals it replaces were written under. -->
  <!-- data-own-keys: Settings covers the workspace, so its keys are its own.
       Space or Enter on a button here presses that button, and never also
       runs GO or Play Selected behind it (utils/hotkeyGuard). -->
  <div
    v-if="isOpen"
    ref="rootEl"
    class="settings-page"
    role="dialog"
    aria-modal="true"
    tabindex="-1"
    data-own-keys
    :aria-label="t('settings.title')"
  >
    <header class="settings-page-header">
      <h2>{{ t('settings.title') }}</h2>
      <button class="close-x" :aria-label="t('settings.close')" @click="close">✕</button>
    </header>

    <div class="settings-page-body">
      <!-- The rail persists across panes: that is the whole point of a page
           rather than a stack of modals — you can see what else is here. -->
      <nav class="settings-nav" :aria-label="t('settings.title')">
        <button
          v-for="s in sections"
          :key="s.id"
          type="button"
          class="settings-nav-item"
          :class="{ active: section === s.id }"
          :aria-current="section === s.id ? 'page' : undefined"
          @click="show(s.id)"
        >
          <span class="material-symbols-rounded">{{ s.icon }}</span>
          <span class="settings-nav-label">{{ t(s.labelKey) }}</span>
        </button>
      </nav>

      <div class="settings-panes">
        <SettingsPaneAppearance v-if="section === 'appearance'" />
        <SettingsPanePlayback v-else-if="section === 'playback'" />
        <SettingsPaneAudio v-else-if="section === 'audio'" />
        <SettingsPaneOutputs v-else-if="section === 'outputs'" />
        <SettingsPaneKeyboard v-else-if="section === 'keyboard'" />
        <SettingsPaneSurfaces v-else-if="section === 'surfaces'" />
        <SettingsPaneConnections v-else-if="section === 'connections'" />
        <SettingsPaneProject v-else-if="section === 'project'" />
        <SettingsPaneServer v-else-if="section === 'server'" />
        <SettingsPaneRemote v-else-if="section === 'remote'" />
        <SettingsPaneUsers v-else-if="section === 'users'" />
        <SettingsPaneAbout v-else-if="section === 'about'" />
      </div>
    </div>
  </div>
</template>

<script setup lang="ts">
import SettingsPaneAppearance from './SettingsPaneAppearance.vue';
import SettingsPanePlayback from './SettingsPanePlayback.vue';
import SettingsPaneAudio from './SettingsPaneAudio.vue';
import SettingsPaneOutputs from './SettingsPaneOutputs.vue';
import SettingsPaneKeyboard from './SettingsPaneKeyboard.vue';
import SettingsPaneSurfaces from './SettingsPaneSurfaces.vue';
import SettingsPaneConnections from './SettingsPaneConnections.vue';
import SettingsPaneProject from './SettingsPaneProject.vue';
import SettingsPaneServer from './SettingsPaneServer.vue';
import SettingsPaneRemote from './SettingsPaneRemote.vue';
import SettingsPaneUsers from './SettingsPaneUsers.vue';
import SettingsPaneAbout from './SettingsPaneAbout.vue';

const { t } = useLocalization();
const { section, isOpen, show, close, sections } = useSettingsPage();

const rootEl = ref<HTMLElement | null>(null);

// Opened from the workspace, focus is still on something behind (a cue, a
// button): take it, so the keys pressed in here are Settings' own.
watch(isOpen, (open) => {
  if (!open || !import.meta.client) return;
  void nextTick(() => {
    const root = rootEl.value;
    if (root && !root.contains(document.activeElement)) root.focus({ preventScroll: true });
  });
}, { immediate: true });

// Escape closes, matching every other dismissable surface in the app. Capture
// phase for the same reason the modals use it: the playback hotkey handler
// listens on window in the bubble phase, and Escape is the stop-all default —
// closing Settings must not also panic the show.
//
// On document rather than window: this component is mounted with the app, so
// a window listener here was registered before any pane's. Window capture
// runs before document capture whatever the order, so a pane's own Escape
// (cancelling a key capture or a MIDI Learn) is always seen first.
function onKeydown(e: KeyboardEvent) {
  if (!isOpen.value) return;
  if (e.key === 'Escape') {
    e.preventDefault();
    e.stopPropagation();
    close();
    return;
  }
  // Focus that fell to the page (a button here went away or was disabled
  // under it) comes back to Settings, so the workspace's shortcuts leave this
  // key alone. Delete and Backspace go no further at all: behind Settings
  // they would delete the selected cue. A key in a dialog opened over
  // Settings has focus there, not on the page, and is left alone.
  const active = document.activeElement;
  if (active && active !== document.body) return;
  rootEl.value?.focus({ preventScroll: true });
  if (e.key === 'Delete' || e.key === 'Backspace') e.stopPropagation();
}
onMounted(() => document.addEventListener('keydown', onKeydown, true));
onBeforeUnmount(() => document.removeEventListener('keydown', onKeydown, true));
</script>

<style scoped>
.settings-page {
  position: fixed;
  inset: 0;
  z-index: 1000;
  background: var(--color-background);
  color: var(--color-text-primary);
  display: flex;
  flex-direction: column;
  /* It takes focus only to hold the keys (see onKeydown), not to be seen. */
  outline: none;
}

.settings-page-header {
  display: flex;
  justify-content: space-between;
  align-items: center;
  padding: 16px 20px;
  border-bottom: 1px solid var(--color-border);
  flex: 0 0 auto;
}
/* Phone: clear of the notch and the home indicator (viewport-fit=cover). */
html.is-compact .settings-page-header {
  padding-top: calc(env(safe-area-inset-top) + 10px);
  padding-bottom: 10px;
}
html.is-compact .settings-page-body { padding-bottom: env(safe-area-inset-bottom); }
html.is-compact .close-x { min-width: 44px; min-height: 44px; }

.settings-page-header h2 {
  margin: 0;
  font-size: 18px;
}
.close-x {
  background: none;
  border: none;
  color: var(--color-text-secondary);
  font-size: 18px;
  cursor: pointer;
  line-height: 1;
  padding: 4px 8px;
}
.close-x:hover {
  color: var(--color-text-primary);
}

.settings-page-body {
  flex: 1 1 auto;
  display: flex;
  min-height: 0;
}

/* ---- The rail ---------------------------------------------------------- */
.settings-nav {
  flex: 0 0 220px;
  border-right: 1px solid var(--color-border);
  background: var(--color-surface);
  padding: 12px 8px;
  display: flex;
  flex-direction: column;
  gap: 2px;
  overflow-y: auto;
}
.settings-nav-item {
  display: flex;
  align-items: center;
  gap: var(--spacing-sm, 8px);
  padding: 10px 12px;
  background: none;
  border: none;
  border-radius: 6px;
  cursor: pointer;
  color: var(--color-text-secondary);
  font-size: 13px;
  font-weight: 500;
  text-align: left;
  width: 100%;
  transition: background-color 0.15s, color 0.15s;
}
.settings-nav-item .material-symbols-rounded {
  font-size: 18px;
  color: inherit;
}
.settings-nav-item:hover {
  color: var(--color-text-primary);
  background-color: var(--color-surface-hover);
}
.settings-nav-item.active {
  color: var(--color-accent);
  background-color: var(--color-surface-hover);
}
.settings-nav-item:focus-visible {
  outline: 2px solid var(--color-accent);
  outline-offset: -2px;
}

/* ---- Pane area --------------------------------------------------------- */
.settings-panes {
  flex: 1 1 auto;
  overflow-y: auto;
  padding: 20px 24px 40px;
}

/* Field styling is defined once here and reaches the panes through :deep(),
   because scoped styles stop at the component boundary and every pane builds
   from the same handful of shapes. */
.settings-panes :deep(.settings-pane) {
  display: flex;
  flex-direction: column;
  gap: 18px;
  /* Settings read like prose; a full-width field on a 2560px display is
     unreadable and looks unfinished. */
  max-width: 620px;
}
.settings-panes :deep(.settings-pane-title) {
  margin: 0;
  font-size: 20px;
  font-weight: 600;
  /* Room for the owner badge (.settings-scope) beside the title. */
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 10px;
}

/* A group of settings inside a pane: one look on every pane, so "Stop All" on
   Playback and "Accounts" on Accounts read as the same kind of thing. The rule
   above it is what separates groups; the negative bottom margin pulls the
   group's first field up under it against the pane's 18px gap. */
.settings-panes :deep(.settings-group-title) {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 8px;
  margin: 10px 0 -6px;
  padding-top: 18px;
  border-top: 1px solid var(--color-border);
  font-size: 15px;
  font-weight: 600;
  line-height: 1.3;
  color: var(--color-text-primary);
}

/* Who a setting belongs to: You, This show, This computer or Server. On the
   pane title when the whole pane has one owner, otherwise on each group's
   heading — never on a single field. SettingsScope.vue renders it. */
.settings-panes :deep(.settings-scope) {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  padding: 1px 7px 1px 5px;
  border: 1px solid var(--color-border);
  border-radius: 3px;
  font-size: 10px;
  font-weight: 600;
  line-height: 16px;
  text-transform: uppercase;
  letter-spacing: 0.06em;
  color: var(--color-text-secondary);
  white-space: nowrap;
}
.settings-panes :deep(.settings-scope .material-symbols-rounded) {
  font-size: 13px;
  color: inherit;
}
.settings-panes :deep(.settings-pane-intro) {
  margin: -10px 0 0;
  font-size: 13px;
  color: var(--color-text-secondary);
}
.settings-panes :deep(.settings-field) {
  display: flex;
  flex-direction: column;
  gap: 6px;
}
.settings-panes :deep(.settings-label) {
  display: flex;
  align-items: center;
  gap: 8px;
  font-size: 13px;
  color: var(--color-text-secondary);
  font-weight: 500;
}
.settings-panes :deep(.settings-label--checkbox) {
  flex-direction: row;
  align-items: center;
  color: var(--color-text-primary);
  cursor: pointer;
}
.settings-panes :deep(.settings-select),
.settings-panes :deep(.settings-input) {
  width: 100%;
  padding: 10px 12px;
  background: var(--color-surface);
  color: var(--color-text-primary);
  border: 1px solid var(--color-border);
  border-radius: 6px;
  font-size: 14px;
}
.settings-panes :deep(.settings-select:focus),
.settings-panes :deep(.settings-input:focus) {
  outline: none;
  border-color: var(--color-accent);
}
.settings-panes :deep(.settings-help) {
  margin: 0;
  font-size: 12px;
  color: var(--color-text-secondary);
}
.settings-panes :deep(.settings-actions) {
  display: flex;
  margin-top: 4px;
}

/* Narrow windows: the rail becomes a strip of icons rather than wrapping or
   eating the pane. The floor is 1280px wide, so this is the detached-window
   and split-screen case, not a phone. */
@media (max-width: 900px) {
  .settings-nav {
    flex-basis: 56px;
  }
  .settings-nav-label {
    display: none;
  }
  .settings-nav-item {
    justify-content: center;
  }
}
</style>
