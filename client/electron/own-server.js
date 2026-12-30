// Whether a server address typed or picked for Remote mode means a server on
// this very computer. Kept apart from main.js so it can be tested without
// Electron (client/tests/own-server-tests.js).
const os = require('os');

const bareHost = (h) => String(h || '').toLowerCase()
  .replace(/^\[|\]$/g, '').replace(/%.*$/, '').replace(/\.$/, '');
const bareName = (h) => bareHost(h).replace(/\.local$/, '');

/**
 * Does `url` point at `port` on this computer? By loopback address, by this
 * computer's name (with or without .local), or by one of its own addresses.
 */
function isOwnServerUrl(url, port, { hostname = os.hostname(), interfaces = os.networkInterfaces() } = {}) {
  let u;
  try { u = new URL(/^[a-z]+:\/\//i.test(url) ? url : `http://${url}`); }
  catch { return false; }
  if (Number(u.port || (u.protocol === 'https:' ? 443 : 80)) !== port) return false;

  const host = bareHost(u.hostname);
  if (!host) return false;
  if (host === 'localhost' || host === '127.0.0.1' || host === '::1') return true;
  if (bareName(hostname) && bareName(host) === bareName(hostname)) return true;
  return Object.values(interfaces).flat().some((a) => a && bareHost(a.address) === host);
}

module.exports = { isOwnServerUrl };
