// Dynamically loaded locales from main process
const locales = ref<Record<string, any>>({});
const availableLocalesData = ref<Array<{ code: string; name: string; direction: string }>>([]);

// loadLocales is idempotent — without this guard every component that calls
// useLocalization() re-fetches all 21 locale files from the main process via
// IPC on every invocation, which saturates the IPC channel and starves
// other async work in the renderer (e.g. fetch body reads from the server).
let _loadLocalesPromise: Promise<void> | null = null;
// Choosing the language at startup is done once for the window, not by every
// component that asks for a translation: each of those rebuilt the menu bar.
let _startupLocaleChosen = false;

// A browser (phone remote) has no main process to ask. The locale files are
// bundled instead: a tiny eager index of each file's _metadata for the
// language list, and one lazy chunk per locale, so a phone downloads English
// (the fallback) and the language it shows, not all 2 MB of them.
// The `?meta` query makes the index a module of its own: without it, the eager
// import and the lazy ones are the same module and every locale lands in the
// entry chunk.
const bundledMeta = import.meta.glob('../../locales/*.json',
  { eager: true, import: '_metadata', query: '?meta' }) as Record<string, { nativeName?: string; direction?: string }>;
const bundledLoaders = import.meta.glob('../../locales/*.json',
  { import: 'default' }) as Record<string, () => Promise<any>>;
const codeOf = (file: string) => file.replace(/^.*\/([^/]+)\.json(\?.*)?$/, '$1');

const loadBundledLocale = async (code: string): Promise<void> => {
  if (locales.value[code]) return;
  const file = Object.keys(bundledLoaders).find((f) => codeOf(f) === code);
  if (!file) return;
  try {
    locales.value[code] = await bundledLoaders[file]!();
  } catch (error) {
    console.error(`Failed to load locale ${code}:`, error);
  }
};

const loadLocales = async (): Promise<void> => {
  if (!import.meta.client) return;
  if (_loadLocalesPromise) return _loadLocalesPromise;
  if (!(window as any).electronAPI) {
    _loadLocalesPromise = (async () => {
      availableLocalesData.value = Object.entries(bundledMeta).map(([file, meta]) => ({
        code: codeOf(file),
        name: meta?.nativeName || codeOf(file),
        direction: meta?.direction || 'ltr',
      }));
      let stored = 'en';
      try { stored = localStorage.getItem('liveplay-locale') || 'en'; } catch { /* private mode */ }
      await Promise.all([loadBundledLocale('en'), loadBundledLocale(stored)]);
    })();
    return _loadLocalesPromise;
  }
  _loadLocalesPromise = (async () => {
    try {
      const localesList = await (window as any).electronAPI.getAvailableLocales();
      availableLocalesData.value = localesList;
      const localePromises = localesList.map(async (locale: any) => {
        const data = await (window as any).electronAPI.getLocaleData(locale.code);
        locales.value[locale.code] = data;
      });
      await Promise.all(localePromises);
      // eslint-disable-next-line no-console
      console.log(`Dynamically loaded ${Object.keys(locales.value).length} locales`);
    } catch (error) {
      console.error('Failed to load locales from main process:', error);
      _loadLocalesPromise = null;   // allow a retry on transient failures
      throw error;
    }
  })();
  return _loadLocalesPromise;
};

let _watchingLocale = false;

// Dynamically build available locales from loaded data
export const availableLocales = computed(() => availableLocalesData.value);

export const useLocalization = () => {
  const currentLocale = useState<string>('locale', () => 'en');

  // Initialize locales on first use
  if (import.meta.client && Object.keys(locales.value).length === 0) {
    loadLocales();
  }
  // In a browser each locale is its own chunk: fetch one when it is chosen.
  if (import.meta.client && !(window as any).electronAPI && !_watchingLocale) {
    _watchingLocale = true;
    watch(currentLocale, (code) => { void loadBundledLocale(code); }, { immediate: true });
  }

  // Walk a dotted key through one locale's tree. Returns null when the key
  // isn't there, so the caller can decide what to fall back to.
  const lookup = (locale: any, keys: string[]): string | null => {
    let value: any = locale;
    if (!value) return null;
    for (const k of keys) {
      if (value && typeof value === 'object' && k !== '_metadata') {
        value = value[k];
      } else {
        return null;
      }
    }
    return typeof value === 'string' ? value : null;
  };

  const t = (key: string, params?: Record<string, string | number>): string => {
    const keys = key.split('.');
    // Fall back to English rather than showing the raw key: a string added
    // ahead of its translations should still read as English everywhere,
    // not as "connectionLost.locked".
    const translated = lookup(locales.value[currentLocale.value], keys)
                    ?? lookup(locales.value.en, keys);

    let result = translated ?? key;
    if (params) {
      for (const [param, val] of Object.entries(params)) {
        result = result.replace(`{${param}}`, String(val));
      }
    }
    return result;
  };

  const setLocale = (locale: string) => {
    if (locale in locales.value) {
      currentLocale.value = locale;
      // Save to project if available
      if (import.meta.client) {
        localStorage.setItem('liveplay-locale', locale);
        // Keep the native menu's radio mark on the language actually in force.
        // The menu item's own handler routes through here too, so doing it here
        // rather than at each call site is what makes the two agree — and
        // rebuilding the menu does not re-fire the item, so there is no loop.
        // The system-locale detection below has always done this; a language
        // chosen from the Settings page needs it for the same reason.
        (window as any).electronAPI?.updateMenuLanguage?.(locale);
      }
    }
  };

  const getDirection = (): string => {
    const locale = locales.value[currentLocale.value];
    return (locale as any)?._metadata?.direction || 'ltr';
  };

  // Load saved locale on mount, or detect system locale
  if (import.meta.client && !_startupLocaleChosen) {
    _startupLocaleChosen = true;
    // Wait for locales to load before setting locale
    loadLocales().then(() => {
      const savedLocale = localStorage.getItem('liveplay-locale');
      if (savedLocale && savedLocale in locales.value) {
        currentLocale.value = savedLocale;
        // The main process builds the menu in English before the renderer
        // exists; without this the menu bar came back in English on every
        // launch while the window was in the saved language (#76).
        window.electronAPI?.updateMenuLanguage?.(savedLocale);
      } else if (window.electronAPI && window.electronAPI.getSystemLocale) {
        // No saved preference, try to detect system locale
        window.electronAPI.getSystemLocale().then((systemLocale: string) => {
          // Check if we have a translation for this locale
          if (systemLocale in locales.value) {
            currentLocale.value = systemLocale;
            // Save the detected locale
            localStorage.setItem('liveplay-locale', systemLocale);
            // Update the menu language
            if (window.electronAPI.updateMenuLanguage) {
              window.electronAPI.updateMenuLanguage(systemLocale);
            }
            console.log(`Auto-detected system locale: ${systemLocale}`);
          } else {
            console.log(`System locale ${systemLocale} not available, using default: en`);
          }
        }).catch((error: any) => {
          console.warn('Failed to detect system locale:', error);
        });
      }
    }).catch(() => { _startupLocaleChosen = false; });   // tried again on the next use
  }

  return {
    t,
    currentLocale,
    setLocale,
    availableLocales,
    getDirection
  };
};
