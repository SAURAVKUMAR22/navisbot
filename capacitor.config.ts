import type { CapacitorConfig } from '@capacitor/cli';

const config: CapacitorConfig = {
  appId: 'com.robomanthan.navis',
  appName: 'Navis',
  webDir: '.', // Serve from project root (index.html, app.js, style.css, etc.)

  // ── Android Configuration ────────────────────────────────────
  android: {
    // Allow cleartext (HTTP/WS) traffic for ESP32 local communication
    allowMixedContent: true,
    // Capture all links inside the WebView
    captureAllLinks: true,
    // Build flavor
    buildOptions: {
      signingType: 'apksigner',
    },
  },

  // ── iOS Configuration ────────────────────────────────────────
  ios: {
    // Allow cleartext HTTP/WS for local ESP32
    allowsLinkPreview: false,
    // Content mode
    contentInset: 'automatic',
    // Preferred content mode
    preferredContentMode: 'mobile',
  },

  // ── Server Configuration ─────────────────────────────────────
  // When building for production, web assets are bundled into the app.
  // The server block below is only used during development (live reload).
  // Uncomment the following for live reload during development:
  // server: {
  //   url: 'http://YOUR_DEV_MACHINE_IP:3000',
  //   cleartext: true,
  // },

  plugins: {
    // ── Network plugin: detect WiFi status ────────────────────
    // Used to show connectivity warnings and guide users
    Network: {},

    // ── StatusBar: match app theme ────────────────────────────
    StatusBar: {
      backgroundColor: '#080b1a',
      style: 'DARK',
    },

    // ── SplashScreen: branded loading ────────────────────────
    SplashScreen: {
      launchShowDuration: 2000,
      backgroundColor: '#080b1a',
      showSpinner: false,
      launchAutoHide: true,
      androidSplashResourceName: 'splash',
      iosSplashResourceName: 'splash',
    },
  },
};

export default config;
