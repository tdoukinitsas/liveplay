// =====================================================================
// useCompactLayout.ts
// ---------------------------------------------------------------------
// Is this a phone-sized touch screen? Then the workspace shows one pane at a
// time, switched from a tab bar along the bottom (WorkspaceBar in `deck`
// mode), and the header and transport drop what does not fit a thumb.
//
// Touch AND small, on purpose: a desktop with a mouse keeps its layout in a
// window of any size — narrowing a window is not a request for a phone UI.
// Landscape phones count too (short rather than narrow).
//
// A media query rather than a user-agent sniff: it follows rotation, split
// screen and a tablet's slide-over. The answer is also put on <html> as
// `is-compact`, so stylesheets key on the same rule instead of repeating it:
//     html.is-compact .thing { … }
// which works in scoped styles as written (the scope attribute lands on
// `.thing`). Not `:global(html.is-compact) .thing`: Vue drops the `.thing`.
// =====================================================================

export const COMPACT_QUERY =
  '(any-pointer: coarse) and (max-width: 700px), (any-pointer: coarse) and (max-height: 500px)';

let _wired = false;

export const useCompactLayout = () => {
  const isCompact = useState<boolean>('liveplay:compact', () => false);
  if (import.meta.client && !_wired && typeof window.matchMedia === 'function') {
    _wired = true;
    const mql = window.matchMedia(COMPACT_QUERY);
    const apply = (on: boolean) => {
      isCompact.value = on;
      document.documentElement.classList.toggle('is-compact', on);
    };
    apply(mql.matches);
    mql.addEventListener('change', (e) => apply(e.matches));
  }
  return { isCompact };
};
