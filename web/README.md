# culse Web Frontend

Scheduled for **M4**:

- **Stack**: Preact + TypeScript + native CSS design tokens (3 pure dark retro-precision themes: `green`, `cyan`, `amber`; no light theme).
- **Live Globe**: micro WebGL dot-matrix sphere (~5 KB) with offscreen-cached Canvas 2D fallback, live RX/TX traffic pulses, and automatic `IntersectionObserver` / `visibilitychange` frame pause.
- **Charts**: `uPlot` lazy-loaded only on the node detail view (`24h/7d/30d` for guests, `1h/24h/7d/30d/1y` with `min/max` envelope for admins).
- **Packaging**: pre-compressed static build embedded into `culse-hub` via generated `src/hub/embed_assets.c` (zero runtime filesystem dependency).
