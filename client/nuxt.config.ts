// https://nuxt.com/docs/api/configuration/nuxt-config
export default defineNuxtConfig({
  devtools: {
    enabled: true,

    // Timeline disabled: it wraps every auto-imported composable in a
    // `__nuxtTimelineWrap` at module-top-level, which reads the wrapped
    // binding eagerly. With the useCartItems ↔ useProject auto-import
    // cycle that read hits TDZ and crashes the renderer to a white screen.
    // Re-enable only after breaking the cycle (e.g. move the shared map
    // out of useCartItems into a neutral module imported by both).
    timeline: {
      enabled: false
    }
  },
  ssr: false,
  
  app: {
    head: {
      title: 'LivePlay',
      meta: [
        { charset: 'utf-8' },
        // viewport-fit=cover: draw under a phone's notch and home indicator,
        // and let env(safe-area-inset-*) keep the controls clear of them.
        // interactive-widget: the on-screen keyboard shrinks the layout
        // rather than covering the field being typed into.
        { name: 'viewport', content: 'width=device-width, initial-scale=1, viewport-fit=cover, interactive-widget=resizes-content' },
        // Phone remote, added to a home screen: the browser chrome takes the
        // app's colours, and it opens full screen.
        { name: 'theme-color', content: '#161616', media: '(prefers-color-scheme: dark)' },
        { name: 'theme-color', content: '#ebebeb', media: '(prefers-color-scheme: light)' },
        { name: 'mobile-web-app-capable', content: 'yes' },
        { name: 'apple-mobile-web-app-capable', content: 'yes' },
        { name: 'apple-mobile-web-app-title', content: 'LivePlay' },
        { name: 'apple-mobile-web-app-status-bar-style', content: 'black-translucent' }
      ],
      // Relative, like everything else here (baseURL './'): the same build is
      // served at a server's root and under a reverse proxy's path.
      link: [
        { rel: 'manifest', href: './manifest.webmanifest' },
        { rel: 'apple-touch-icon', href: './pwa/apple-touch-icon.png' }
      ]
    },
    // Use relative paths for Electron
    baseURL: process.env.NODE_ENV === 'production' ? './' : '/',
    buildAssetsDir: '_nuxt/',
    cdnURL: process.env.NODE_ENV === 'production' ? './' : ''
  },

  css: [
    // assets/ lives at the project root (shared with Electron), so use the
    // rootDir alias (~~) rather than the srcDir alias (~), which now points
    // at app/ under Nuxt 4.
    '~~/assets/styles/main.scss',
    // The Properties panel's timeline editors (Playback, Events) share one
    // frame; see the header of the file.
    '~~/assets/styles/timeline.scss'
  ],

  vite: {
    css: {
      preprocessorOptions: {
        scss: {
          additionalData: '@use "~~/assets/styles/variables.scss" as *;'
        }
      }
    }
  },

  modules: [],

  // Preserve the pre-Nuxt-4 non-strict TypeScript behaviour for this project.
  typescript: {
    strict: false
  },

  compatibilityDate: '2025-10-31'
})