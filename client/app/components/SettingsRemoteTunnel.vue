<template>
  <!-- Phone remote away from the venue: a Cloudflare Tunnel run by the
       desktop app next to the local audio server. Who may come through it
       is the server's rule (a paired device, never the PIN); this group only
       starts the tunnel and hands out one-time codes onto it. -->
  <h4 class="settings-group-title">{{ t('tunnel.group') }}</h4>
  <section class="settings-field">
    <p class="settings-help">{{ t('tunnel.intro') }}</p>

    <p v-if="!bridge" class="settings-help settings-help--muted">{{ t('tunnel.desktopOnly') }}</p>
    <template v-else-if="snap">
      <div class="tunnel-modes" role="radiogroup" :aria-label="t('tunnel.group')">
        <label class="settings-label settings-label--checkbox">
          <input type="radio" value="quick" :checked="mode === 'quick'" :disabled="busy" @change="setMode('quick')" />
          {{ t('tunnel.quick') }}
        </label>
        <p class="settings-help settings-help--muted">{{ t('tunnel.quickHelp') }}</p>
        <label class="settings-label settings-label--checkbox">
          <input type="radio" value="named" :checked="mode === 'named'" :disabled="busy" @change="setMode('named')" />
          {{ t('tunnel.named') }}
        </label>
        <p class="settings-help settings-help--muted">{{ t('tunnel.namedHelp', { port }) }}</p>
      </div>

      <div v-if="mode === 'named'" class="tunnel-named">
        <label class="settings-label">{{ t('tunnel.hostname') }}</label>
        <input v-model="hostDraft" class="settings-input" type="text" spellcheck="false"
               autocomplete="off" placeholder="remote.example.org" :disabled="busy" />
        <label class="settings-label">{{ t('tunnel.token') }}</label>
        <input v-model="tokenDraft" class="settings-input" type="password" spellcheck="false"
               autocomplete="off" :disabled="busy || !snap.config.canStoreToken"
               :placeholder="snap.config.hasToken ? t('tunnel.tokenSaved') : t('tunnel.tokenPlaceholder')" />
        <p v-if="!snap.config.canStoreToken" class="settings-help settings-help--warn">{{ t('tunnel.noSecureStorage') }}</p>
        <p class="settings-help settings-help--muted">{{ t('tunnel.tokenHelp') }}</p>
        <div class="settings-actions">
          <button class="settings-btn settings-btn--primary" :disabled="busy || !namedDirty" @click="saveNamed">
            {{ t('remote.save') }}
          </button>
          <button v-if="snap.config.hasToken" class="settings-btn" :disabled="busy" @click="forgetToken">
            {{ t('tunnel.forgetToken') }}
          </button>
        </div>
      </div>

      <!-- Where it stands, and the one switch. -->
      <div class="tunnel-status" :class="`is-${snap.status}`" role="status">
        <span class="material-symbols-rounded">{{ statusIcon }}</span>
        <span>{{ statusText }}</span>
      </div>
      <code v-if="snap.status === 'online' && snap.url" class="remote-url">{{ snap.url }}</code>
      <p v-if="snap.status === 'online' && warningText" class="settings-help settings-help--warn" role="alert">
        {{ warningText }}
      </p>
      <p v-if="snap.status === 'online' && snap.serverSynced === false && !syncedByUs" class="settings-help settings-help--warn">
        {{ t('tunnel.notSynced') }}
      </p>
      <div class="settings-actions">
        <button v-if="!snap.config.enabled" class="settings-btn settings-btn--primary" :disabled="busy" @click="start">
          <span class="material-symbols-rounded">public</span>{{ t('tunnel.start') }}
        </button>
        <button v-else class="settings-btn" :disabled="busy" @click="stop">
          <span class="material-symbols-rounded">public_off</span>{{ t('tunnel.stop') }}
        </button>
        <button v-if="snap.status === 'online'" class="settings-btn" :disabled="busy || accountsOn" @click="newCode">
          <span class="material-symbols-rounded">qr_code_2</span>{{ t('tunnel.showCode') }}
        </button>
      </div>
      <p v-if="snap.config.enabled" class="settings-help settings-help--muted">{{ t('tunnel.runningHelp') }}</p>
      <p v-if="accountsOn" class="settings-help settings-help--muted">{{ t('tunnel.accountsOn') }}</p>

      <!-- A one-time code onto the tunnel, for a phone that has never been on
           the venue Wi-Fi. Works once, for two minutes; the pairing it makes
           lasts like any other. -->
      <div v-if="code && snap.status === 'online'" class="remote-connect tunnel-code">
        <div v-if="secondsLeft > 0" class="remote-qr">
          <svg :viewBox="`0 0 ${codeQr.size} ${codeQr.size}`" shape-rendering="crispEdges" role="img"
               :aria-label="t('tunnel.codeLabel')">
            <rect :width="codeQr.size" :height="codeQr.size" fill="#fff" />
            <path :d="codeQr.path" fill="#000" />
          </svg>
        </div>
        <div class="remote-connect-text">
          <p v-if="secondsLeft > 0" class="tunnel-countdown">{{ countdown }}</p>
          <p v-else class="settings-help settings-help--warn">{{ t('tunnel.codeExpired') }}</p>
          <p class="settings-help">{{ t('tunnel.codeHelp') }}</p>
          <div class="settings-actions">
            <button class="settings-btn" :disabled="busy" @click="newCode">{{ t('tunnel.newCode') }}</button>
            <button class="settings-btn" @click="hideCode">{{ t('tunnel.hideCode') }}</button>
          </div>
        </div>
      </div>

      <p v-if="error" class="settings-help settings-help--warn">{{ error }}</p>
    </template>
  </section>
</template>

<script setup lang="ts">
import type { RemoteSettings, RemoteHandover } from '~/composables/useLiveplayServer';
import { qrSvg } from '~/utils/qrSvg';

const props = defineProps<{ settings: RemoteSettings }>();
const emit = defineEmits<{ (e: 'changed', s: RemoteSettings): void }>();

const { t } = useLocalization();
const server = useLiveplayServer();
const bridge: any = typeof window !== 'undefined' ? (window as any).electronAPI?.liveplayTunnel : null;

interface TunnelSnapshot {
  status: 'off' | 'downloading' | 'starting' | 'online' | 'restarting' | 'error';
  url: string | null;
  host: string | null;
  error: string | null;
  detail?: string;
  progress: number | null;
  serverSynced: boolean | null;
  // Online, yet a phone would get a 502: what cloudflared showed about why.
  warning?: { code: 'noRoute' | 'wrongService' | 'originUnreachable'; service: string | null;
             host: string; expected: string } | null;
  version: string | null;
  config: { enabled: boolean; mode: 'quick' | 'named'; hostname: string; hasToken: boolean; canStoreToken: boolean };
}

const snap       = ref<TunnelSnapshot | null>(null);
const busy       = ref(false);
const error      = ref<string | null>(null);
const hostDraft  = ref('');
const tokenDraft = ref('');
const syncedByUs = ref(false);

const port      = computed(() => props.settings.port);
const mode      = computed(() => snap.value?.config.mode ?? 'quick');
const accountsOn = computed(() => !!server.authRequired);
const namedDirty = computed(() => !!snap.value &&
  (hostDraft.value.trim() !== snap.value.config.hostname || !!tokenDraft.value.trim()));

function adopt(s: any) {
  if (!s) return;
  if (s.error && !s.status) { error.value = s.error; return; }
  const first = !snap.value;
  snap.value = s;
  if (first || !namedDirty.value) hostDraft.value = s.config.hostname;
}

async function call(fn: () => Promise<any>) {
  busy.value = true;
  error.value = null;
  try { adopt(await fn()); }
  catch (e: any) { error.value = String(e?.message ?? e); }
  finally { busy.value = false; }
}

const setMode     = (m: 'quick' | 'named') => call(() => bridge.setConfig({ mode: m }));
const saveNamed   = async () => {
  const patch: any = { hostname: hostDraft.value.trim() };
  if (tokenDraft.value.trim()) patch.token = tokenDraft.value.trim();
  await call(() => bridge.setConfig(patch));
  if (!error.value) tokenDraft.value = '';
};
const forgetToken = () => call(() => bridge.setConfig({ token: '' }));
const start       = () => call(() => bridge.start());
const stop        = () => { hideCode(); return call(() => bridge.stop()); };

// ---- What the status line says ------------------------------------------------
const REASONS = ['remoteMode', 'namedIncomplete', 'unverified', 'unsupported', 'download',
                 'badToken', 'rateLimited', 'network', 'exited', 'serverDown'];
const reasonText = computed(() => {
  const r = snap.value?.error;
  if (!r) return '';
  return REASONS.includes(r) ? t(`tunnel.reason.${r}`) : r;
});
const warningText = computed(() => {
  const w = snap.value?.warning;
  if (!w) return '';
  return t(`tunnel.warning.${w.code}`, { host: w.host, service: w.service ?? '?', expected: w.expected });
});
const statusText = computed(() => {
  const s = snap.value;
  if (!s) return '';
  switch (s.status) {
    case 'downloading': return t('tunnel.statusDownloading', {
      version: s.version ?? '', percent: Math.round((s.progress ?? 0) * 100) });
    case 'starting':    return t('tunnel.statusStarting');
    case 'online':      return t('tunnel.statusOnline');
    case 'restarting':  return t('tunnel.statusRestarting', { reason: reasonText.value });
    case 'error':       return reasonText.value;
    default:            return t('tunnel.statusOff');
  }
});
const statusIcon = computed(() => ({
  off: 'cloud_off', downloading: 'downloading', starting: 'progress_activity',
  online: 'cloud_done', restarting: 'sync_problem', error: 'error',
} as Record<string, string>)[snap.value?.status ?? 'off'] || 'cloud_off');

// ---- The server must know the tunnel's host ------------------------------------
// The desktop app tells it as this machine. With accounts on that needs an
// administrator, so the app cannot, and this signed-in pane does it instead.
watch(() => [snap.value?.status, snap.value?.host, snap.value?.serverSynced, props.settings.tunnelHost], async () => {
  const s = snap.value;
  if (!s || s.status !== 'online' || !s.host || s.serverSynced !== false) return;
  if (props.settings.tunnelHost === s.host) { syncedByUs.value = true; return; }
  try {
    emit('changed', await server.patchRemote({ tunnelHost: s.host }));
    syncedByUs.value = true;
  } catch { syncedByUs.value = false; }
});

// ---- One-time code --------------------------------------------------------------
const code        = ref<RemoteHandover | null>(null);
const expiresAt   = ref(0);
const now         = ref(Date.now());
let tick: ReturnType<typeof setInterval> | null = null;
const secondsLeft = computed(() => Math.max(0, Math.ceil((expiresAt.value - now.value) / 1000)));
const countdown   = computed(() => {
  const s = secondsLeft.value;
  return `${Math.floor(s / 60)}:${String(s % 60).padStart(2, '0')}`;
});
const codeQr = computed(() => qrSvg(code.value?.url ?? ''));

async function newCode() {
  busy.value = true;
  error.value = null;
  try {
    const h = await server.requestHandover();
    code.value = h;
    expiresAt.value = Date.now() + h.expiresIn * 1000;
    now.value = Date.now();
    if (!tick) tick = setInterval(() => { now.value = Date.now(); }, 1000);
  } catch (e: any) {
    error.value = serverReason(e);
  } finally {
    busy.value = false;
  }
}
function hideCode() {
  code.value = null;
  if (tick) { clearInterval(tick); tick = null; }
}

// The server's own words from a rest() error ("409 Conflict — {"error":"…"}").
function serverReason(e: any): string {
  const msg = String(e?.message ?? e);
  const m = /\{.*\}/.exec(msg);
  if (m) { try { return JSON.parse(m[0]).error || msg; } catch { /* as is */ } }
  return msg;
}

let unsubscribe: (() => void) | null = null;
onMounted(async () => {
  if (!bridge) return;
  unsubscribe = bridge.onStatus?.((s: TunnelSnapshot) => adopt(s)) ?? null;
  adopt(await bridge.get());
});
onBeforeUnmount(() => {
  unsubscribe?.();
  hideCode();
});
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
.settings-help--muted { opacity: 0.6; font-size: 12px; }
.settings-help--warn  { color: #ffc400; }
.tunnel-modes .settings-help { margin: 0 0 8px 24px; }
.tunnel-named { margin: 4px 0 8px 24px; display: flex; flex-direction: column; gap: 4px; }
.tunnel-status {
  display: flex;
  align-items: center;
  gap: 8px;
  margin-top: 12px;
  font-size: 13px;
  .material-symbols-rounded { font-size: 18px; }
  &.is-online .material-symbols-rounded { color: #42be65; }
  &.is-error .material-symbols-rounded,
  &.is-restarting .material-symbols-rounded { color: #ffc400; }
  &.is-starting .material-symbols-rounded { animation: tunnel-spin 1.1s linear infinite; }
}
@keyframes tunnel-spin { to { transform: rotate(360deg); } }
.remote-url {
  display: block;
  font-size: 14px;
  padding: 6px 0;
  word-break: break-all;
  user-select: all;
}
.remote-connect { display: flex; gap: 20px; align-items: flex-start; flex-wrap: wrap; margin-top: 12px; }
.remote-connect-text { flex: 1 1 220px; min-width: 0; }
.remote-qr {
  flex: 0 0 auto;
  width: 176px;
  height: 176px;
  border-radius: 6px;
  overflow: hidden;
  background: #fff;
  svg { display: block; width: 100%; height: 100%; }
}
.tunnel-countdown {
  font-size: 28px;
  font-variant-numeric: tabular-nums;
  margin: 0 0 4px;
}
</style>
