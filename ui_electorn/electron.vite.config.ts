import { resolve } from 'node:path'
import { defineConfig } from 'electron-vite'
import react from '@vitejs/plugin-react'

export default defineConfig({
  main: {
    build: { lib: { entry: resolve(__dirname, 'src/main/index.ts') } }
  },
  preload: { build: { lib: { entry: resolve(__dirname, 'src/preload/index.ts') } } },
  renderer: {
    root: resolve(__dirname, 'src/renderer'),
    plugins: [react()],
    build: {
      assetsInlineLimit: 32768,
      modulePreload: false,
      rollupOptions: { input: resolve(__dirname, 'src/renderer/index.html') }
    }
  }
})
