// usage:  node client/tests/own-server-tests.js        (from the repo root)
//
// Remote mode pointed at this computer's own server: a wrong "no" stops the
// server the user just asked for, a wrong "yes" leaves one running that isn't
// wanted any more.
const { isOwnServerUrl } = require('../electron/own-server');

let failures = 0;
const me = {
  hostname: 'Studio-Mac.local',
  interfaces: {
    lo0: [{ address: '127.0.0.1' }, { address: '::1' }],
    en0: [{ address: '192.168.1.20' }, { address: 'fe80::1c2b:3aff:fe4d:5e6f%en0' }, { address: '2001:db8::20' }],
  },
};
const check = (url, expected, port = 4480) => {
  const actual = isOwnServerUrl(url, port, me);
  console.log(`${actual === expected ? 'PASS' : 'FAIL'}  ${JSON.stringify(url)} on ${port} is ${expected ? '' : 'not '}this computer's`);
  if (actual !== expected) failures++;
};

for (const url of [
  'http://localhost:4480', 'http://127.0.0.1:4480', 'http://127.0.0.1:4480/', 'http://[::1]:4480', 'localhost:4480',
  'http://studio-mac:4480', 'http://Studio-Mac.local:4480', 'http://studio-mac.local.:4480',
  'http://192.168.1.20:4480', 'http://[2001:db8::20]:4480',
]) check(url, true);
check('http://127.0.0.1:4500', true, 4500);
check('http://127.0.0.1', true, 80);

for (const url of [
  'http://192.168.1.21:4480', 'http://other-mac.local:4480', 'http://studio-mac.example.com:4480',
  'http://127.0.0.1:4481', 'http://192.168.1.20:4500', 'http://127.0.0.1', '', 'http://', undefined,
]) check(url, false);

console.log(failures ? `\n${failures} check(s) failed` : '\nAll checks passed');
process.exit(failures ? 1 : 0);
