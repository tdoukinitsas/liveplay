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
    <!-- A paired phone on the venue Wi-Fi, while a tunnel runs: carry on
         at the tunnel's address with a one-time code, no PIN needed there. -->
    <section v-if="awayOffer" class="settings-field">
      <h4 class="settings-group-title">{{ t('tunnel.awayTitle') }}</h4>
      <p class="settings-help">{{ t('tunnel.awayHelp') }}</p>
      <div class="settings-actions">
        <button class="settings-btn settings-btn--primary" :disabled="busy" @click="goAway">
          <span class="material-symbols-rounded">public</span>{{ t('tunnel.awayButton') }}
        </button>
      </div>
      <p v-if="awayError" class="settings-help settings-help--warn">{{ awayError }}</p>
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
          <input type="checkbox" :checked="settings.enabled" :disabled="busy" @change="toggle" />
          {{ t('remote.enable') }}
        </label>
        <p class="settings-help">{{ t('remote.enableHelp') }}</p>
        <p v-if="!settings.servesUi" class="settings-help settings-help--warn">{{ t('remote.noUi') }}</p>
        <p v-if="loopbackOnly" class="settings-help settings-help--warn">
          {{ t('remote.loopbackOnly', { bind: settings.bind }) }}
        </p>
        <p v-if="server.authRequired" class="settings-help settings-help--muted">{{ t('remote.accountsOn') }}</p>
      </section>

      <template v-if="settings.enabled">
        <!-- ==========================================================
             2. How a phone gets here: the address, as text and as a QR
             code. The address only — the PIN is typed on the phone, so a
             photo of this screen is not a way in.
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

            <label class="settings-label">{{ t('remote.pin') }}</label>
            <div class="remote-pin-row">
              <code class="remote-pin" :class="{ 'is-hidden': !showPin }">
                {{ showPin ? settings.pin : '•'.repeat(settings.pin.length) }}
              </code>
              <button class="settings-btn" :aria-pressed="showPin" @click="showPin = !showPin">
                <span class="material-symbols-rounded">{{ showPin ? 'visibility_off' : 'visibility' }}</span>
                {{ showPin ? t('remote.hidePin') : t('remote.showPin') }}
              </button>
              <button class="settings-btn" :disabled="busy" @click="rotatePin">{{ t('remote.newPin') }}</button>
              <button class="settings-btn" :disabled="busy" @click="pinFormOpen = !pinFormOpen">{{ t('remote.setPin') }}</button>
            </div>
            <div v-if="pinFormOpen" class="settings-inline-form">
              <input v-model="pinDraft" class="settings-input" type="text" inputmode="numeric"
                     autocomplete="off" :placeholder="t('remote.pinRule')" maxlength="10"
                     @keydown.enter="savePin" />
              <div class="settings-actions">
                <button class="settings-btn settings-btn--primary" :disabled="busy || !pinDraftValid" @click="savePin">
                  {{ t('remote.savePin') }}
                </button>
                <button class="settings-btn" @click="pinFormOpen = false; pinDraft = ''">{{ t('users.cancel') }}</button>
              </div>
            </div>
            <p class="settings-help settings-help--muted">{{ t('remote.pinHelp') }}</p>
            <p v-if="settings.pausedFor > 0" class="settings-help settings-help--warn">
              {{ t('remote.paused', { minutes: Math.ceil(settings.pausedFor / 60) }) }}
            </p>
          </div>
        </section>

        <SettingsRemoteTunnel v-if="server.isLocalServer && !inBrowser" :settings="settings" @changed="adopt" />
      </template>

      <!-- ============================================================
           3. Paired devices. Shown while off, too: they are refused while
           off, not forgotten, and this is where to forget them.
           ============================================================ -->
      <h4 class="settings-group-title">{{ t('remote.groupDevices') }}</h4>
      <section class="settings-field">
        <p v-if="!settings.devices.length" class="settings-help settings-help--muted">{{ t('remote.noDevices') }}</p>
        <ul v-else class="remote-devices">
          <li v-for="d in settings.devices" :key="d.id" class="remote-device">
            <span class="material-symbols-rounded">smartphone</span>
            <span class="remote-device-main">
              <span class="remote-device-name">{{ d.name }}</span>
              <span class="remote-device-meta">
                {{ t('remote.lastUsed', { when: when(d.lastUsedAt) }) }}<template v-if="d.away"> · {{ t('tunnel.awayDevice') }}</template>
              </span>
            </span>
            <button class="settings-btn" :disabled="busy" @click="revoke(d.id)">{{ t('remote.revoke') }}</button>
          </li>
        </ul>
        <div v-if="settings.devices.length > 1" class="settings-actions">
          <button class="settings-btn" :disabled="busy" @click="revokeAll">{{ t('remote.revokeAll') }}</button>
        </div>
        <p class="settings-help settings-help--muted">{{ t('remote.devicesHelp') }}</p>
      </section>

      <!-- ============================================================
           4. Behind a reverse proxy. Rarely needed, so last.
           ============================================================ -->
      <h4 class="settings-group-title">{{ t('remote.groupAdvanced') }}</h4>
      <section class="settings-field">
        <label class="settings-label">{{ t('remote.allowedHosts') }}</label>
        <textarea v-model="hostsDraft" class="settings-input settings-input--multiline" rows="3"
                  spellcheck="false" :placeholder="'liveplay.example.org'" />
        <p class="settings-help">{{ t('remote.allowedHostsHelp', { names: settings.machineNames.join(', ') || '—' }) }}</p>
        <label class="settings-label settings-label--checkbox">
          <input v-model="trustDraft" type="checkbox" />
          {{ t('remote.trustProxy') }}
        </label>
        <p class="settings-help">{{ t('remote.trustProxyHelp') }}</p>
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

const settings    = ref<RemoteSettings | null>(null);
const forbidden   = ref(false);
const loadError   = ref<string | null>(null);
const actionError = ref<string | null>(null);
const busy        = ref(false);
const showPin     = ref(false);
const pinFormOpen = ref(false);
const pinDraft    = ref('');
const hostsDraft  = ref('');
const trustDraft  = ref(false);
const lanAddresses = ref<string[]>([]);
const selectedUrl  = ref('');

const inBrowser = IN_BROWSER;

// ---- Away from the venue (a phone, while a tunnel runs) ---------------------
const awayOffer = computed(() => inBrowser && !!server.tunnelUrl && !server.viaTunnel);
const awayError = ref<string | null>(null);
async function goAway() {
  busy.value = true;
  awayError.value = null;
  try {
    const h = await server.requestHandover();
    window.location.assign(h.url);
  } catch (e: any) {
    const msg = String(e?.message ?? e);
    const m = /\{.*\}/.exec(msg);
    let reason = msg;
    if (m) { try { reason = JSON.parse(m[0]).error || msg; } catch { /* as is */ } }
    awayError.value = reason;
    busy.value = false;
  }
}

const pinDraftValid = computed(() => /^\d{6,10}$/.test(pinDraft.value));

function adopt(s: RemoteSettings) {
  settings.value = s;
  hostsDraft.value = s.allowedHosts.join('\n');
  trustDraft.value = s.trustProxy;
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
const rotatePin = () => act(() => server.patchRemote({ pin: 'rotate' })).then(() => { showPin.value = true; });
const savePin  = async () => {
  if (!pinDraftValid.value) return;
  await act(() => server.patchRemote({ pin: pinDraft.value }));
  if (!actionError.value) { pinDraft.value = ''; pinFormOpen.value = false; }
};
const revoke    = (id: string) => act(() => server.revokeRemoteDevice(id));
const revokeAll = () => {
  if (!window.confirm(t('remote.revokeAllConfirm'))) return;
  return act(() => server.revokeAllRemoteDevices());
};

const parsedHosts = computed(() =>
  hostsDraft.value.split(/[\s,]+/).map(h => h.trim().toLowerCase()).filter(Boolean));
const advancedDirty = computed(() => !!settings.value && (
  trustDraft.value !== settings.value.trustProxy ||
  parsedHosts.value.join('\n') !== settings.value.allowedHosts.join('\n')));
const saveAdvanced = () => act(() =>
  server.patchRemote({ allowedHosts: parsedHosts.value, trustProxy: trustDraft.value }));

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

function when(unix: number): string {
  if (!unix) return '—';
  return new Date(unix * 1000).toLocaleString();
}

onMounted(async () => {
  void load();
  if (inBrowser) void server.checkPairing();
  try {
    const list = await (window as any).electronAPI?.liveplayServer?.getLanAddresses?.();
    if (Array.isArray(list) && server.isLocalServer) lanAddresses.value = list.map((a: any) => a.address);
  } catch { /* not the desktop app: the server URL is offered instead */ }
});

// A phone paired, a device was revoked elsewhere, another desk flipped it.
watch(() => server.remoteRevision, () => { if (!busy.value) void load(); });
</script>

<style lang="scss" scoped>
.settings-actions { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; margin-top: 12px; }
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
.remote-pin-row { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; }
.remote-pin {
  font-size: 22px;
  letter-spacing: 0.25em;
  font-variant-numeric: tabular-nums;
  min-width: 8ch;
  user-select: all;
  &.is-hidden { user-select: none; }
}
.remote-devices { list-style: none; margin: 0; padding: 0; display: flex; flex-direction: column; gap: 6px; }
.remote-device {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 8px 10px;
  border: 1px solid var(--color-border, #444);
  border-radius: 6px;
}
.remote-device-main { flex: 1; display: flex; flex-direction: column; min-width: 0; }
.remote-device-name { font-size: 13px; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
.remote-device-meta { font-size: 11px; opacity: 0.65; }
</style>
