import react from '@vitejs/plugin-react';
import { defineConfig } from 'vite';

// Same alias convention as web_companion: @chirp/proto points to the ts-proto output of proto/ts,
// @chirp/app-protocol points to the app-side protocol layer in apps/shared/protocol
// (tsconfig paths map to these one-to-one; the app does not depend on sdks/ — that is the game integration surface).
export default defineConfig({
  plugins: [react()],
  clearScreen: false,
  server: {
    port: 5180,
    strictPort: true,
  },
  build: {
    outDir: 'dist',
  },
  resolve: {
    alias: [
      { find: '@chirp/proto', replacement: new URL('../../proto/ts/proto', import.meta.url).pathname },
      { find: '@chirp/app-protocol', replacement: new URL('../shared/protocol/src', import.meta.url).pathname },
    ],
  },
});
