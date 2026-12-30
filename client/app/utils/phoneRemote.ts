// Pure helpers for phone remote, kept apart from useLiveplayServer so the
// client tests can import them without Nuxt (client/tests/phone-remote-tests.mjs).

// Where a browser should look for the server: the page's own location, minus
// the file name. The server serves the UI and the API from one origin, so this
// is right whether the page came straight from it (http://192.168.1.20:4480/)
// or through a reverse proxy that mounts it under a path
// (https://venue.example/liveplay/). Null outside http(s), e.g. file://.
export function pageServerBase(loc: Pick<Location, 'protocol' | 'origin' | 'pathname'> | undefined =
  typeof window !== 'undefined' ? window.location : undefined): string | null {
  if (!loc || !/^https?:$/.test(loc.protocol)) return null;
  const dir = loc.pathname.replace(/[^/]*$/, '').replace(/\/+$/, '');
  return loc.origin + dir;
}

// How tall the app should be when it runs from an iPhone's home screen.
//
// There the page is drawn under the status bar (viewport-fit=cover with
// black-translucent), yet iOS still reports a viewport the status bar's height
// short: 100%, 100dvh and innerHeight all stop that far above the bottom, and
// the tab bar floats over a black band. The screen's own size is right, so the
// app takes that — but only when the window spans the screen's full width (an
// iPad in Split View or Stage Manager does not) and the gap is about a status
// bar. Anything larger is the keyboard, which iOS lays over the page anyway.
//
// Which of the reported heights comes up short differs between iOS
// versions, so the smallest of them is passed in, and a full-width app gets
// the screen's height even when none is short: in a home-screen app that IS
// the window.
//
//   'clear'  not a full-screen home-screen app: let the stylesheet decide
//   'keep'   a passing gap (the keyboard): change nothing
//   number   the height in CSS pixels to give the app
export interface StandaloneView {
  standalone: boolean;        // navigator.standalone: iOS home-screen app
  innerWidth: number;
  innerHeight: number;        // the smallest reported viewport height
  screenWidth: number;        // screen.width / screen.height (portrait on iOS)
  screenHeight: number;
}
export const STATUS_BAR_GAP_MAX = 80;

export function standaloneAppHeight(v: StandaloneView): number | 'clear' | 'keep' {
  if (!v.standalone) return 'clear';
  const long = Math.max(v.screenWidth, v.screenHeight);
  const short = Math.min(v.screenWidth, v.screenHeight);
  const portrait = v.innerHeight >= v.innerWidth;
  const fullWidth = portrait ? short : long;
  const fullHeight = portrait ? long : short;
  if (Math.abs(v.innerWidth - fullWidth) > 1) return 'clear';
  if (fullHeight - v.innerHeight > STATUS_BAR_GAP_MAX) return 'keep';
  return fullHeight;
}
