// LivePlay phone remote — service worker.
//
// Pass-through on purpose: it exists so a phone can install LivePlay to its
// home screen (some browsers want a worker for that), not to cache anything.
// A show controller must never run yesterday's code against today's server,
// and with no server there is nothing to control, so "offline" is not a mode
// worth having. Every request goes to the network exactly as without a worker.
self.addEventListener('install', () => self.skipWaiting());
self.addEventListener('activate', (event) => event.waitUntil(self.clients.claim()));
self.addEventListener('fetch', () => { /* no respondWith: the browser fetches as usual */ });
