import { defineConfig } from "vite";

export default defineConfig({
  oxc: {
    jsx: { runtime: "automatic", importSource: "preact" }
  },
  build: {
    outDir: "dist",
    emptyOutDir: true,
    sourcemap: false,
    target: "es2022"
  },
  server: {
    proxy: {
      "/api": "http://127.0.0.1:28080",
      "/ws": { target: "ws://127.0.0.1:28080", ws: true }
    }
  }
});
