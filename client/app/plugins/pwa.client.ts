// =====================================================================
// plugins/pwa.client.ts — installable phone remote
// ---------------------------------------------------------------------
// Registers the pass-through service worker (public/sw.js) so a phone can add
// LivePlay to its home screen and open it full screen. Only in a browser (the
// desktop app is already an app) and only in a secure context, which is where
// browsers allow service workers at all: HTTPS through a reverse proxy, or
// localhost. On a plain http:// LAN address this does nothing, and the page
// still works — iOS can add it to the home screen regardless.
//
// It also gives an iPhone home-screen app its full height: iOS reports that
// viewport a status bar short (see standaloneAppHeight), which left a black
// band under the tab bar. The answer goes in --app-height, which main.scss
// uses for html, body and #__nuxt when it is set.
//
// And it keeps the top of that app sharp. With nothing fixed at the top edge,
// iOS 26 lays a soft blur over whatever sits under and just below the status
// bar — our header. With an opaque fixed element touching that edge, Safari
// takes its colour instead and draws the status bar area solid. So an iPhone
// home-screen app gets a strip the height of the status bar in the header's
// colour (.status-bar-strip in main.scss). It takes no taps, sits under every
// modal, and has no height where there is no status bar (landscape).
// =====================================================================
import { defineNuxtPlugin } from 'nuxt/app';
import { IN_BROWSER } from '~/composables/useLiveplayServer';
import { standaloneAppHeight } from '~/utils/phoneRemote';

function fitStandalone() {
  const nav = navigator as Navigator & { standalone?: boolean };
  if (nav.standalone !== true) return;
  const root = document.documentElement;
  const apply = () => {
    const h = standaloneAppHeight({
      standalone: true, innerWidth: window.innerWidth,
      innerHeight: Math.min(window.innerHeight, root.clientHeight,
                            window.visualViewport?.height ?? Infinity),
      screenWidth: window.screen.width, screenHeight: window.screen.height,
    });
    if (h === 'clear') root.style.removeProperty('--app-height');
    else if (h !== 'keep') root.style.setProperty('--app-height', `${h}px`);
  };
  apply();
  if (!document.querySelector('.status-bar-strip')) {
    const strip = document.createElement('div');
    strip.className = 'status-bar-strip';
    strip.setAttribute('aria-hidden', 'true');
    document.body.appendChild(strip);
  }
  window.addEventListener('resize', apply);
  window.addEventListener('orientationchange', () => setTimeout(apply, 300));
}

export default defineNuxtPlugin(() => {
  if (!IN_BROWSER) return;
  fitStandalone();
  if (!window.isSecureContext || !('serviceWorker' in navigator)) return;
  // Relative to the page, so it works under a proxy's path prefix too.
  navigator.serviceWorker.register('./sw.js', { scope: './' }).catch((e) => {
    console.warn('[pwa] service worker registration failed:', e);
  });
});
