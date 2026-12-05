import { defineConfig } from "vite";
import preact from "@preact/preset-vite";

export default defineConfig({
  plugins: [preact()],
  build: {
    outDir: "dist",
    emptyOutDir: true,
    sourcemap: false,
    target: "es2022",
    rollupOptions: {
      output: {
        manualChunks(id) {
          if (id.includes("uplot")) return "charts";
        }
      }
    }
  },
  server: {
    proxy: {
      "/api": "http://127.0.0.1:28080",
      "/ws": { target: "ws://127.0.0.1:28080", ws: true }
    }
  }
});
