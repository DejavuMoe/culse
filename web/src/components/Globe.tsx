import { useEffect, useRef } from "preact/hooks";
import type { NodeState, ThemeId } from "../types";
import { isLand } from "../landmask";

export interface RegionSummary {
  code: string;
  name: string;
  lat: number;
  lon: number;
  nodes: NodeState[];
  online: number;
  rx: number;
  tx: number;
}

export function summariseRegions(nodes: NodeState[]): RegionSummary[] {
  const map = new Map<string, RegionSummary>();
  for (const n of nodes) {
    if (!n.region || n.lat === undefined || n.lon === undefined) continue;
    let r = map.get(n.region);
    if (!r) {
      r = { code: n.region, name: n.region_name || n.region, lat: n.lat, lon: n.lon, nodes: [], online: 0, rx: 0, tx: 0 };
      map.set(n.region, r);
    }
    r.nodes.push(n);
    if (n.online) r.online++;
    r.rx += n.rx_bps || 0;
    r.tx += n.tx_bps || 0;
  }
  return [...map.values()].sort((a, b) => b.nodes.length - a.nodes.length || a.code.localeCompare(b.code));
}

interface V3 { x: number; y: number; z: number; }

function ll2v(lat: number, lon: number): V3 {
  const phi = ((90 - lat) * Math.PI) / 180;
  const th = ((lon + 180) * Math.PI) / 180;
  return { x: -Math.sin(phi) * Math.cos(th), y: Math.cos(phi), z: Math.sin(phi) * Math.sin(th) };
}

function rot(v: V3, lon: number, lat: number): V3 {
  const cy = Math.cos(lon), sy = Math.sin(lon);
  const x1 = v.x * cy + v.z * sy;
  const z1 = -v.x * sy + v.z * cy;
  const cx = Math.cos(lat), sx = Math.sin(lat);
  return { x: x1, y: v.y * cx - z1 * sx, z: v.y * sx + z1 * cx };
}

// Dot lattice: ~2.6° rows, longitude step widened toward the poles so density stays even.
const DOTS: V3[] = [];
for (let lat = -58; lat <= 80; lat += 2.6) {
  const step = 2.6 / Math.max(0.2, Math.cos((lat * Math.PI) / 180));
  for (let lon = -180; lon < 180; lon += step) {
    if (isLand(lat, lon)) DOTS.push(ll2v(lat, lon));
  }
}

// Coarser lattice for the thumbnail globe in the summary strip.
const DOTS_S: V3[] = [];
for (let lat = -54; lat <= 78; lat += 7.5) {
  const step = 7.5 / Math.max(0.25, Math.cos((lat * Math.PI) / 180));
  for (let lon = -180; lon < 180; lon += step) {
    if (isLand(lat, lon)) DOTS_S.push(ll2v(lat, lon));
  }
}

interface Palette { hi: string; lo: string; dot: string; ok: string; err: string; rx: string; tx: string; ink2: string; mono: string; }

function readPalette(): Palette {
  const cs = getComputedStyle(document.documentElement);
  const g = (k: string, d: string) => cs.getPropertyValue(k).trim() || d;
  return {
    hi: g("--globe-hi", "#fdfcfa"),
    lo: g("--globe-lo", "#e6e3dc"),
    dot: g("--globe-dot", "31, 30, 28"),
    ok: g("--ok", "#4c8a49"),
    err: g("--err", "#c4472f"),
    rx: g("--rx", "#3b72a8"),
    tx: g("--tx", "#c45a2a"),
    ink2: g("--ink-2", "#55524c"),
    mono: g("--mono", "monospace")
  };
}

interface Arc { from: V3; to: V3; kind: "rx" | "tx"; p: number; sp: number; }

interface GlobeProps {
  regions: RegionSummary[];
  theme: ThemeId;
  selected: string;
  onSelect: (code: string) => void;
  /** bumps when a new live sample arrives; used to spawn traffic arcs */
  tick: number;
  /** thumbnail: no labels, arcs or pointer handling, just a slowly turning globe with beacons */
  compact?: boolean;
}

export function Globe({ regions, theme, selected, onSelect, tick, compact = false }: GlobeProps) {
  const wrapRef = useRef<HTMLDivElement | null>(null);
  const cvRef = useRef<HTMLCanvasElement | null>(null);
  const st = useRef({
    lon: (-120 * Math.PI) / 180,
    lat: (18 * Math.PI) / 180,
    tLon: null as number | null,
    tLat: null as number | null,
    drag: false,
    moved: 0,
    hover: false,
    visible: true,
    lx: 0,
    ly: 0,
    arcs: [] as Arc[],
    hits: [] as Array<{ code: string; x: number; y: number }>,
    regions,
    selected,
    pal: null as Palette | null
  });
  st.current.regions = regions;
  st.current.selected = selected;

  useEffect(() => { st.current.pal = null; }, [theme]);

  // Aim at the selected region.
  useEffect(() => {
    const r = regions.find((x) => x.code === selected);
    if (!r) return;
    st.current.tLon = (-(r.lon + 90) * Math.PI) / 180;
    st.current.tLat = Math.max(-0.6, Math.min(0.8, (r.lat * Math.PI) / 180));
  }, [selected]);

  // Spawn an arc between busy regions on each live tick.
  useEffect(() => {
    const act = regions.filter((r) => r.online > 0 && r.rx + r.tx > 0).sort((a, b) => b.rx + b.tx - (a.rx + a.tx));
    if (compact || act.length < 2 || st.current.arcs.length > 10) return;
    const a = act[tick % act.length];
    const b = act[(tick + 1 + (tick % Math.max(1, act.length - 1))) % act.length];
    if (a === b) return;
    const kind = tick % 2 ? "tx" : "rx";
    st.current.arcs.push({ from: ll2v(a.lat, a.lon), to: ll2v(b.lat, b.lon), kind, p: 0, sp: 0.009 + Math.random() * 0.004 });
  }, [tick]);

  useEffect(() => {
    const wrap = wrapRef.current;
    const io = wrap ? new IntersectionObserver((e) => { st.current.visible = e[0]?.isIntersecting ?? true; }) : null;
    if (wrap && io) io.observe(wrap);
    const reduced = window.matchMedia("(prefers-reduced-motion: reduce)").matches;
    let raf = 0;

    const frame = () => {
      raf = requestAnimationFrame(frame);
      const cv = cvRef.current;
      const s = st.current;
      if (!cv || !s.visible || document.hidden) return;
      if (!s.pal) s.pal = readPalette();
      const P = s.pal;

      const dpr = Math.min(window.devicePixelRatio || 1, 2);
      const w = cv.clientWidth, h = cv.clientHeight;
      if (!w || !h) return;
      if (cv.width !== Math.round(w * dpr) || cv.height !== Math.round(h * dpr)) {
        cv.width = Math.round(w * dpr);
        cv.height = Math.round(h * dpr);
      }
      const ctx = cv.getContext("2d");
      if (!ctx) return;
      ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
      ctx.clearRect(0, 0, w, h);

      if (s.tLon !== null && s.tLat !== null && !s.drag) {
        let d = s.tLon - s.lon;
        while (d > Math.PI) d -= Math.PI * 2;
        while (d < -Math.PI) d += Math.PI * 2;
        s.lon += d * 0.07;
        s.lat += (s.tLat - s.lat) * 0.07;
        if (Math.abs(d) < 0.004 && Math.abs(s.tLat - s.lat) < 0.004) { s.tLon = null; s.tLat = null; }
      } else if (!s.drag && !s.hover && !reduced) {
        s.lon += 0.0011;
      }

      const R = Math.min(w, h) * (compact ? 0.48 : 0.45);
      const cx = w / 2, cy = h / 2;

      if (!compact) {
        // Soft contact shadow
        const sh = ctx.createRadialGradient(cx, cy + R * 0.96, 0, cx, cy + R * 0.96, R * 0.9);
        sh.addColorStop(0, `rgba(${P.dot}, 0.10)`);
        sh.addColorStop(1, `rgba(${P.dot}, 0)`);
        ctx.fillStyle = sh;
        ctx.beginPath(); ctx.ellipse(cx, cy + R * 0.98, R * 0.85, R * 0.12, 0, 0, Math.PI * 2); ctx.fill();
      }

      const body = ctx.createRadialGradient(cx - R * 0.38, cy - R * 0.42, R * 0.05, cx, cy, R);
      body.addColorStop(0, P.hi);
      body.addColorStop(1, P.lo);
      ctx.fillStyle = body;
      ctx.beginPath(); ctx.arc(cx, cy, R, 0, Math.PI * 2); ctx.fill();
      ctx.strokeStyle = `rgba(${P.dot}, 0.10)`;
      ctx.lineWidth = 1;
      ctx.stroke();

      // Land dots, front hemisphere only; alpha + size follow the surface normal.
      const dots = compact ? DOTS_S : DOTS;
      for (let i = 0; i < dots.length; i++) {
        const r = rot(dots[i], s.lon, s.lat);
        if (r.z <= 0.02) continue;
        const sz = compact ? 0.5 + r.z * 0.45 : 0.7 + r.z * 0.85;
        ctx.fillStyle = `rgba(${P.dot}, ${(0.12 + r.z * 0.55).toFixed(3)})`;
        ctx.beginPath();
        ctx.arc(cx + r.x * R, cy - r.y * R, sz, 0, Math.PI * 2);
        ctx.fill();
      }

      // Traffic arcs: short comet tails lifted off the surface.
      for (let i = s.arcs.length - 1; i >= 0; i--) {
        const a = s.arcs[i];
        a.p += a.sp;
        if (a.p >= 1.25) { s.arcs.splice(i, 1); continue; }
        const head = Math.min(1, a.p), tail = Math.max(0, a.p - 0.35);
        ctx.beginPath();
        let open = false;
        for (let k = 0; k <= 14; k++) {
          const t = tail + (head - tail) * (k / 14);
          const lift = 1 + Math.sin(t * Math.PI) * 0.1;
          const vx = a.from.x * (1 - t) + a.to.x * t;
          const vy = a.from.y * (1 - t) + a.to.y * t;
          const vz = a.from.z * (1 - t) + a.to.z * t;
          const l = Math.hypot(vx, vy, vz) || 1;
          const r = rot({ x: (vx / l) * lift, y: (vy / l) * lift, z: (vz / l) * lift }, s.lon, s.lat);
          if (r.z < 0.04) { open = false; continue; }
          const px = cx + r.x * R, py = cy - r.y * R;
          if (!open) { ctx.moveTo(px, py); open = true; } else ctx.lineTo(px, py);
        }
        ctx.strokeStyle = a.kind === "rx" ? P.rx : P.tx;
        ctx.globalAlpha = Math.max(0, Math.min(1, (1.25 - a.p) * 2.5));
        ctx.lineWidth = 1.25;
        ctx.lineCap = "round";
        ctx.stroke();
        ctx.globalAlpha = 1;
      }

      // Region beacons
      s.hits = [];
      ctx.font = `500 10.5px ${P.mono}`;
      ctx.textBaseline = "middle";
      for (const reg of s.regions) {
        const r = rot(ll2v(reg.lat, reg.lon), s.lon, s.lat);
        if (r.z <= 0.05) continue;
        const x = cx + r.x * R, y = cy - r.y * R;
        const col = reg.online > 0 ? P.ok : P.err;
        const on = s.selected === reg.code;
        ctx.fillStyle = col;
        if (compact) {
          ctx.beginPath(); ctx.arc(x, y, 1.9, 0, Math.PI * 2); ctx.fill();
          continue;
        }
        s.hits.push({ code: reg.code, x, y });
        ctx.globalAlpha = 0.18 + r.z * 0.22;
        ctx.beginPath(); ctx.arc(x, y, on ? 9 : 6.5, 0, Math.PI * 2); ctx.fill();
        ctx.globalAlpha = 1;
        ctx.beginPath(); ctx.arc(x, y, on ? 3.6 : 3, 0, Math.PI * 2); ctx.fill();
        if (on || reg.nodes.length > 1 || r.z > 0.55) {
          ctx.fillStyle = P.ink2;
          ctx.globalAlpha = on ? 1 : 0.55 + r.z * 0.4;
          // Near the right limb the label flips to the left of its beacon so the canvas edge never clips it.
          const flip = r.x > 0.5;
          const off = on ? 14 : 11;
          ctx.textAlign = flip ? "right" : "left";
          ctx.fillText(reg.nodes.length > 1 ? `${reg.code} ${reg.nodes.length}` : reg.code, flip ? x - off : x + off, y + 0.5);
          ctx.textAlign = "left";
          ctx.globalAlpha = 1;
        }
      }
    };

    raf = requestAnimationFrame(frame);
    return () => { cancelAnimationFrame(raf); io?.disconnect(); };
  }, []);

  if (compact) {
    return <span class="globe-s" ref={wrapRef as never}><canvas ref={cvRef} aria-hidden="true" /></span>;
  }

  return (
    <div
      class="globe"
      ref={wrapRef}
      onPointerEnter={() => { st.current.hover = true; }}
      onPointerLeave={() => { st.current.hover = false; st.current.drag = false; }}
      onPointerDown={(e) => {
        const s = st.current;
        s.drag = true; s.moved = 0; s.tLon = null; s.tLat = null; s.lx = e.clientX; s.ly = e.clientY;
        (e.currentTarget as HTMLElement).setPointerCapture(e.pointerId);
      }}
      onPointerMove={(e) => {
        const s = st.current;
        if (!s.drag) return;
        const dx = e.clientX - s.lx, dy = e.clientY - s.ly;
        s.moved += Math.abs(dx) + Math.abs(dy);
        s.lon += dx * 0.007;
        s.lat = Math.max(-0.9, Math.min(0.9, s.lat + dy * 0.007));
        s.lx = e.clientX; s.ly = e.clientY;
      }}
      onPointerUp={(e) => {
        const s = st.current;
        s.drag = false;
        if (s.moved > 5 || !cvRef.current) return;
        const rc = cvRef.current.getBoundingClientRect();
        const x = e.clientX - rc.left, y = e.clientY - rc.top;
        let best: { code: string; d: number } | null = null;
        for (const h of s.hits) {
          const d = Math.hypot(x - h.x, y - h.y);
          if (d <= 16 && (!best || d < best.d)) best = { code: h.code, d };
        }
        if (best) onSelect(s.selected === best.code ? "ALL" : best.code);
      }}
      onPointerCancel={() => { st.current.drag = false; }}
    >
      <canvas ref={cvRef} aria-label="节点地理分布，拖动旋转，点击标记筛选地区" role="img" />
    </div>
  );
}
