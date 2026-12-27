// The audio server answers only to host names it knows, so it has to be told
// the Cloudflare Tunnel's. The desktop app does that itself while accounts are
// off; with accounts on it takes an administrator, so the signed-in window
// does it here. For the whole window rather than the settings pane: a quick
// tunnel has a new address after every start, with or without Settings open.
import { ref, watch } from 'vue';
import { useLiveplayServer } from '~/composables/useLiveplayServer';

// The server did not take the running tunnel's address (not signed in, or not
// as an administrator).
const syncFailed = ref(false);
let installed = false;

const isQuick = (host: string | null) => !!host?.endsWith('.trycloudflare.com');

export function useTunnelSync() {
  const bridge: any = (globalThis as any).electronAPI?.liveplayTunnel;
  if (bridge && !installed) {
    installed = true;
    install(bridge);
  }
  return { syncFailed };
}

function install(bridge: any) {
  const server = useLiveplayServer();
  const snap = ref<any>(null);
  let given: string | null = null;            // what this window told the server
  let queue: Promise<void> = Promise.resolve();   // one change at a time, in order

  const tell = async (host: string | null) => {
    await server.patchRemote({ tunnelHost: host });
    given = host;
  };

  async function sync() {
    const s = snap.value;
    if (!s?.config || !server.connected || !server.isLocalServer) return;
    if (s.status === 'online' && s.host) {
      if (s.serverSynced !== false || given === s.host) { syncFailed.value = false; return; }
      try { await tell(s.host); syncFailed.value = false; }
      catch { syncFailed.value = true; }
      return;
    }
    syncFailed.value = false;
    // A quick tunnel's address is gone for good once it stops, so phones on
    // the venue Wi-Fi must not be offered it any longer.
    if (isQuick(given)) {
      try { await tell(null); } catch { /* the next address replaces it */ }
    }
  }

  watch(() => [snap.value?.status, snap.value?.host, snap.value?.serverSynced,
               server.connected, server.isLocalServer, server.authUser?.id], () => {
    // Off or reconnected: tell the server again next time, whatever it had.
    if ((!server.connected || snap.value?.status === 'off') && !isQuick(given)) given = null;
    queue = queue.then(sync);
  });

  bridge.onStatus?.((s: any) => { snap.value = s; });
  bridge.get?.().then((s: any) => { snap.value ??= s; }).catch(() => {});
}
