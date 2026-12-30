<template>
  <div class="settings-pane">
    <h3 class="settings-pane-title">
      {{ t('settings.sectionRemote') }}
      <SettingsScope scope="server" />
    </h3>
    <p class="settings-pane-intro">{{ t('remote.intro') }}</p>

    <!-- Only the computer running the server (or an administrator, once
         accounts are on) may change this. A phone, or a desk connected to a
         server elsewhere, is told so rather than shown controls that 403. -->
    <!-- A signed-in phone on the venue Wi-Fi, while a tunnel runs: the
         address to carry on at away from it (it signs in there again). -->
    <section v-if="awayOffer" class="settings-field">
      <h4 class="settings-group-title">{{ t('tunnel.awayTitle') }}</h4>
      <p class="settings-help">{{ t('tunnel.awayHelp') }}</p>
      <div class="settings-actions">
        <a class="settings-btn settings-btn--primary" :href="server.tunnelUrl ?? undefined">
          <span class="material-symbols-rounded">public</span>{{ t('tunnel.awayButton') }}
        </a>
      </div>
    </section>
    <p v-if="inBrowser && server.viaTunnel" class="settings-notice settings-notice--info">
      <span class="material-symbols-rounded">public</span>
      {{ t('tunnel.viaTunnelNote') }}
    </p>

    <p v-if="forbidden" class="settings-notice settings-notice--info">
      <span class="material-symbols-rounded">lock</span>
      {{ t('remote.onlyHere') }}
    </p>
    <p v-else-if="loadError" class="settings-help settings-help--warn">{{ loadError }}</p>

    <template v-else-if="settings">
      <!-- ============================================================
           1. On / off. Off is the default and the state after a fresh
           install; nothing below matters until somebody turns it on.
           ============================================================ -->
      <section class="settings-field">
        <label class="settings-label settings-label--checkbox">
          <input type="checkbox" :checked="settings.enabled" :disabled="busy || (!settings.enabled && !accountsOn)" @change="toggle" />
          {{ t('remote.enable') }}
        </label>
        <p class="settings-help">{{ t('remote.enableHelp') }}</p>
        <p v-if="!settings.servesUi" class="settings-help settings-help--warn">{{ t('remote.noUi') }}</p>
        <p v-if="loopbackOnly" class="settings-help settings-help--warn">
          {{ t('remote.loopbackOnly', { bind: settings.bind }) }}
        </p>
        <p v-if="accountsOn" class="settings-help settings-help--muted">{{ t('remote.accountsOn') }}</p>
        <p v-else class="settings-help settings-help--warn">
          {{ settings.enabled ? t('remote.accountsOff') : t('remote.needsAccounts') }}
          <button class="settings-link" type="button" @click="openSettings('users')">{{ t('remote.openAccounts') }}</button>
        </p>
      </section>

      <template v-if="settings.enabled && accountsOn">
        <!-- ==========================================================
             2. How a phone gets here: the address, as text and as a QR
             code. The address only, never a credential.
             ========================================================== -->
        <h4 class="settings-group-title">{{ t('remote.groupConnect') }}</h4>
        <section class="settings-field remote-connect">
          <div v-if="qrPath" class="remote-qr" :title="selectedUrl">
            <svg :viewBox="`0 0 ${qrSize} ${qrSize}`" shape-rendering="crispEdges" role="img"
                 :aria-label="t('remote.qrLabel', { url: selectedUrl })">
              <rect :width="qrSize" :height="qrSize" fill="#fff" />
              <path :d="qrPath" fill="#000" />
            </svg>
          </div>
          <div class="remote-connect-text">
            <label class="settings-label">{{ t('remote.address') }}</label>
            <select v-if="urls.length > 1" v-model="selectedUrl" class="settings-select">
              <option v-for="u in urls" :key="u" :value="u">{{ u }}</option>
            </select>
            <code v-else-if="selectedUrl" class="remote-url">{{ selectedUrl }}</code>
            <p v-else class="settings-help settings-help--warn">{{ t('remote.noAddress') }}</p>
            <p class="settings-help">{{ t('remote.addressHelp') }}</p>

          </div>
        </section>

      </template>

      <!-- Also while accounts are off: a tunnel that still runs can be
           stopped here. -->
      <SettingsRemoteTunnel v-if="settings.enabled && server.isLocalServer && !inBrowser"
                            :settings="settings" @changed="adopt" />

      <!-- ============================================================
           3. Behind a reverse proxy. Rarely needed, so last.
           ============================================================ -->
      <h4 class="settings-group-title">{{ t('remote.groupAdvanced') }}</h4>
      <section class="settings-field">
        <label class="settings-label">{{ t('remote.allowedHosts') }}</label>
        <textarea v-model="hostsDraft" class="settings-input settings-input--multiline" rows="3"
                  spellcheck="false" :placeholder="'liveplay.example.org'" />
        <p class="settings-help">{{ t('remote.allowedHostsHelp', { names: settings.machineNames.join(', ') || '—' }) }}</p>
        <div class="settings-actions">
          <button class="settings-btn settings-btn--primary" :disabled="busy || !advancedDirty" @click="saveAdvanced">
            {{ t('remote.save') }}
          </button>
        </div>
      </section>

      <p v-if="actionError" class="settings-help settings-help--warn">{{ actionError }}</p>
    </template>
  </div>
</template>

<script setup lang="ts">
import { encode } from 'uqr';
import type { RemoteSettings } from '~/composables/useLiveplayServer';
import { IN_BROWSER } from '~/composables/useLiveplayServer';

const { t } = useLocalization();
const server = useLiveplayServer();
const { open: openSettings } = useSettingsPage();

const settings    = ref<RemoteSettings | null>(null);
const forbidden   = ref(false);
const loadError   = ref<string | null>(null);
const actionError = ref<string | null>(null);
const busy        = ref(false);
const hostsDraft  = ref('');
const lanAddresses = ref<string[]>([]);
const selectedUrl  = ref('');

const inBrowser = IN_BROWSER;

// Phones sign in, so there have to be accounts before this can be switched on.
const accountsOn = computed(() => !!settings.value?.authRequired);

// ---- Away from the venue (a signed-in phone, while a tunnel runs) -----------
const awayOffer = computed(() => inBrowser && !!server.tunnelUrl && !server.viaTunnel);

function adopt(s: RemoteSettings) {
  settings.value = s;
  hostsDraft.value = s.allowedHosts.join('\n');
}

async function load() {
  try {
    adopt(await server.fetchRemote());
    forbidden.value = false;
    loadError.value = null;
  } catch (e: any) {
    const msg = String(e?.message ?? e);
    if (msg.startsWith('403')) forbidden.value = true;
    else loadError.value = msg;
  }
}

async function act(fn: () => Promise<RemoteSettings>) {
  busy.value = true;
  actionError.value = null;
  try {
    adopt(await fn());
  } catch (e: any) {
    actionError.value = String(e?.message ?? e);
  } finally {
    busy.value = false;
  }
}

const toggle   = (e: Event) => act(() => server.patchRemote({ enabled: (e.target as HTMLInputElement).checked }));

const parsedHosts = computed(() =>
  hostsDraft.value.split(/[\s,]+/).map(h => h.trim().toLowerCase()).filter(Boolean));
const advancedDirty = computed(() => !!settings.value &&
  parsedHosts.value.join('\n') !== settings.value.allowedHosts.join('\n'));
const saveAdvanced = () => act(() => server.patchRemote({ allowedHosts: parsedHosts.value }));

// ---- The address a phone opens ----------------------------------------------
const loopbackOnly = computed(() =>
  !!settings.value && /^(127\.|::1$|localhost$)/.test(settings.value.bind));

// Where a phone can reach this server. On the server's own computer that is
// each LAN address the desktop app can see; from anywhere else, the address
// this desk already uses (when it is not loopback). The machine's `.local`
// name is offered too: it survives a DHCP lease change, where the phones on
// the venue Wi-Fi resolve it.
const urls = computed<string[]>(() => {
  const s = settings.value;
  if (!s) return [];
  const out: string[] = [];
  for (const a of lanAddresses.value) out.push(`http://${a}:${s.port}/`);
  if (!server.isLocalServer) {
    try {
      const u = new URL(server.serverUrl);
      if (!/^(127\.|localhost$|\[::1\]$)/.test(u.hostname)) out.push(`${u.origin}/`);
    } catch { /* not a URL: nothing to offer */ }
  }
  for (const n of s.machineNames) {
    if (!n.includes('.')) out.push(`http://${n.toLowerCase()}.local:${s.port}/`);
  }
  return [...new Set(out)];
});
watch(urls, (list) => {
  if (!list.includes(selectedUrl.value)) selectedUrl.value = list[0] ?? '';
}, { immediate: true });

// The QR code as one SVG path: no innerHTML, and crisp at any size.
const qr = computed(() => selectedUrl.value
  ? encode(selectedUrl.value, { ecc: 'M', border: 2 }) : null);
const qrSize = computed(() => qr.value?.size ?? 0);
const qrPath = computed(() => {
  const q = qr.value;
  if (!q) return '';
  let d = '';
  q.data.forEach((row, y) => row.forEach((on, x) => { if (on) d += `M${x} ${y}h1v1h-1z`; }));
  return d;
});

onMounted(async () => {
  void load();
  if (inBrowser) void server.checkRemote();
  try {
    const list = await (window as any).electronAPI?.liveplayServer?.getLanAddresses?.();
    if (Array.isArray(list) && server.isLocalServer) lanAddresses.value = list.map((a: any) => a.address);
  } catch { /* not the desktop app: the server URL is offered instead */ }
});

// Another desk flipped it, the tunnel opened or closed, or accounts were
// switched on or off.
watch([() => server.remoteRevision, () => server.authRequired], () => { if (!busy.value) void load(); });
</script>

<style lang="scss" scoped>
.settings-actions { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; margin-top: 12px; }
a.settings-btn { text-decoration: none; }
.settings-btn {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  padding: 6px 14px;
  border-radius: 4px;
  border: 1px solid var(--color-border, #444);
  background: transparent;
  color: inherit;
  cursor: pointer;
  font-size: 13px;
  &:disabled { opacity: 0.45; cursor: default; }
  &--primary {
    background: var(--color-accent-custom, #DA1E28);
    border-color: transparent;
    color: var(--color-on-accent, #fff);
  }
  .material-symbols-rounded { font-size: 16px; }
}
.settings-notice {
  display: flex;
  align-items: center;
  gap: 8px;
  padding: 10px 12px;
  border-radius: 4px;
  font-size: 13px;
  margin: 8px 0 16px;
  &--info { background: rgba(127, 127, 127, 0.12); }
}
.settings-input--multiline { font-family: monospace; resize: vertical; }
.settings-inline-form { margin-top: 8px; }
.settings-help--muted { opacity: 0.6; font-size: 12px; }
.settings-help--warn  { color: #ffc400; }
.settings-link {
  background: none;
  border: none;
  padding: 0;
  color: inherit;
  font: inherit;
  text-decoration: underline;
  cursor: pointer;
}

.remote-connect { display: flex; gap: 20px; align-items: flex-start; flex-wrap: wrap; }
.remote-connect-text { flex: 1 1 260px; min-width: 0; }
.remote-qr {
  flex: 0 0 auto;
  width: 176px;
  height: 176px;
  padding: 0;
  border-radius: 6px;
  overflow: hidden;
  background: #fff;
  svg { display: block; width: 100%; height: 100%; }
}
.remote-url {
  display: block;
  font-size: 14px;
  padding: 6px 0;
  word-break: break-all;
  user-select: all;
}
</style>
