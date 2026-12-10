import type { CapacitorConfig } from '@capacitor/cli'

const config: CapacitorConfig = {
  appId: 'io.gridtrader.app',
  appName: 'GridTrader',
  webDir: 'dist',
  backgroundColor: '#08090B',
  android: {
    allowMixedContent: false,
    backgroundColor: '#08090B',
  },
  server: {
    androidScheme: 'https',
    url: 'https://your-vps.example.com',
    allowNavigation: ['your-vps.example.com'],
    errorPath: 'offline.html',
  },
  plugins: {
    SystemBars: {
      style: 'DARK',
    },
    StatusBar: {
      overlaysWebView: false,
      style: 'DARK',
      backgroundColor: '#08090B',
    },
  },
}

export default config
