import { useEffect, useRef } from "preact/hooks";
import type { NodeState, ThemeId } from "../types";
import { getCanvasPalette, syncCanvasSize } from "../canvas";
import { isLand, releaseLandMask } from "../landmask";
import { reducedMotion } from "./Num";
import { regionName } from "../i18n";
import { board } from "../i18n/board";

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
      r = { code: n.region, name: regionName(n.region, n.region_name), lat: n.lat, lon: n.lon, nodes: [], online: 0, rx: 0, tx: 0 };
      map.set(n.region, r);
    }
    r.nodes.push(n);
    if (n.online) r.online++;
    r.rx += n.rx_bps || 0;
    r.tx += n.tx_bps || 0;
  }
  return [...map.values()].sort((a, b) => b.nodes.length - a.nodes.length || a.code.localeCompare(b.code));
}

function ll2xyz(lat: number, lon: number): [number, number, number] {
  const phi = ((90 - lat) * Math.PI) / 180;
  const th = ((lon + 180) * Math.PI) / 180;
  return [-Math.sin(phi) * Math.cos(th), Math.cos(phi), Math.sin(phi) * Math.sin(th)];
}

/** Lazy packed [x, y, z, ...] dot lattices built on first Globe mount; frees landmask right after. */
let dotsFull: Float32Array | null = null;
let dotsSmall: Float32Array | null = null;

function buildLattice(latMin: number, latMax: number, latStep: number, minCos: number): Float32Array {
  const tmp: number[] = [];
  for (let lat = latMin; lat <= latMax; lat += latStep) {
    const step = latStep / Math.max(minCos, Math.cos((lat * Math.PI) / 180));
    for (let lon = -180; lon < 180; lon += step) {
      if (!isLand(lat, lon)) continue;
      const [x, y, z] = ll2xyz(lat, lon);
      tmp.push(x, y, z);
    }
  }
  return new Float32Array(tmp);
}

function getDots(compact: boolean): Float32Array {
  if (!dotsFull || !dotsSmall) {
    dotsFull = buildLattice(-58, 80, 2.6, 0.2);
    dotsSmall = buildLattice(-54, 78, 7.5, 0.25);
    releaseLandMask();
  }
  return compact ? dotsSmall : dotsFull;
}

const DOT_BUCKETS = 6;
const SPIN_RAD_PER_SEC = 0.066;
const AIM_RATE_PER_SEC = 4.3;
const IDLE_SPIN_INTERVAL_MS = 40; // ~25fps for slow 0.066 rad/s idle spin (0.3px/frame), 60fps for drag/aim/arcs

interface RegionVec { reg: RegionSummary; x: number; y: number; z: number; }
/** A region on the facing side this frame. edge fades it in and out at the rim. */
interface Beacon { reg: RegionSummary; x: number; y: number; rz: number; x1: number; on: boolean; hov: boolean; edge: number; }
/** Where a label sits beside its dot (right, left, above, below), how much further out, and how far it has faded in. */
interface LabelState { pos: number; ext: number; a: number; }

const LABEL_H = 11;
/** Seconds a label takes to fade in or out when it gains or loses its place. */
const LABEL_FADE_S = 0.16;
const HOVER_HIT_PX = 12;
const labelText = (reg: RegionSummary) => (reg.nodes.length > 1 ? `${reg.code} ${reg.nodes.length}` : reg.code);

/** Unit steps for the four places: right, left, above, below. */
const LABEL_DIRS: Array<[number, number]> = [[1, 0], [-1, 0], [0, -1], [0, 1]];

/** The box a label takes in each of its four places, ext px further out; the text is drawn from its left edge. */
function labelBox(b: Beacon, pos: number, tw: number, ext = 0): [number, number] {
  const off = (b.on ? 13 : b.hov ? 12 : 10) + ext;
  if (pos === 0) return [b.x + off, b.y - LABEL_H / 2];
  if (pos === 1) return [b.x - off - tw, b.y - LABEL_H / 2];
  if (pos === 2) return [b.x - tw / 2, b.y - off + 2 - LABEL_H];
  return [b.x - tw / 2, b.y + off - 2];
}
/** What the last frame drew, kept on the canvas element so a test can check labels for overlaps. */
interface LabelRect { code: string; x: number; y: number; w: number; h: number; }
type LabelledCanvas = HTMLCanvasElement & { globeLabels?: { labels: LabelRect[]; dots: Array<{ code: string; x: number; y: number }> } };
interface Arc { fx: number; fy: number; fz: number; tx: number; ty: number; tz: number; kind: "rx" | "tx"; p: number; sp: number; }

type GlobeCamera =
  | { kind: "spin" }
  | { kind: "paused" }
  | { kind: "aiming"; targetLon: number; targetLat: number }
  | { kind: "dragging"; pointerId: number; lastX: number; lastY: number; moved: number };

interface GlobeProps {
  regions: RegionSummary[];
  theme: ThemeId;
  selected: string | null;
  onSelect: (code: string | null) => void;
  /** a region pointed at here or in the list beside the globe: its dot is raised and its label always shown */
  hovered?: string | null;
  onHover?: (code: string | null) => void;
  tick: number;
  compact?: boolean;
  /** pauses continuous spin (e.g. compact thumbnail pauses while main atlas globe is open) */
  paused?: boolean;
}

/** Pre-bakes the static radial-gradient sphere + shadow into an offscreen canvas. */
function buildBgCache(w: number, h: number, dpr: number, compact: boolean): HTMLCanvasElement {
  const pal = getCanvasPalette();
  const off = document.createElement("canvas");
  off.width = Math.max(1, Math.round(w * dpr));
  off.height = Math.max(1, Math.round(h * dpr));
  const ctx = off.getContext("2d");
  if (!ctx) return off;

  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  const R = Math.min(w, h) * (compact ? 0.48 : 0.45);
  const cx = w / 2, cy = h / 2;

  if (!compact) {
    const sh = ctx.createRadialGradient(cx, cy + R * 0.96, 0, cx, cy + R * 0.96, R * 0.9);
    sh.addColorStop(0, `rgba(${pal.globeDot}, 0.10)`);
    sh.addColorStop(1, `rgba(${pal.globeDot}, 0)`);
    ctx.fillStyle = sh;
    ctx.beginPath();
    ctx.ellipse(cx, cy + R * 0.98, R * 0.85, R * 0.12, 0, 0, Math.PI * 2);
    ctx.fill();
  }

  const body = ctx.createRadialGradient(cx - R * 0.38, cy - R * 0.42, R * 0.05, cx, cy, R);
  body.addColorStop(0, pal.globeHi);
  body.addColorStop(1, pal.globeLo);
  ctx.fillStyle = body;
  ctx.beginPath();
  ctx.arc(cx, cy, R, 0, Math.PI * 2);
  ctx.fill();
  ctx.strokeStyle = `rgba(${pal.globeDot}, 0.10)`;
  ctx.lineWidth = 1;
  ctx.stroke();
  return off;
}

/** Pre-bakes 6 depth-shaded circle sprites so front-hemisphere dots blit via drawImage instead of 800+ ctx.arc/frame. */
function buildDotSprites(dpr: number, compact: boolean): { imgs: HTMLCanvasElement[]; half: Float32Array } {
  const pal = getCanvasPalette();
  const imgs: HTMLCanvasElement[] = [];
  const half = new Float32Array(DOT_BUCKETS);
  for (let b = 0; b < DOT_BUCKETS; b++) {
    const zMid = (b + 0.5) / DOT_BUCKETS;
    const rad = compact ? 0.5 + zMid * 0.45 : 0.7 + zMid * 0.85;
    const pad = Math.ceil(rad + 1);
    const css = pad * 2;
    half[b] = pad;
    const c = document.createElement("canvas");
    c.width = Math.max(2, Math.round(css * dpr));
    c.height = Math.max(2, Math.round(css * dpr));
    const g = c.getContext("2d");
    if (g) {
      g.setTransform(dpr, 0, 0, dpr, 0, 0);
      g.fillStyle = `rgba(${pal.globeDot}, ${(0.12 + zMid * 0.55).toFixed(3)})`;
      g.beginPath();
      g.arc(pad, pad, rad, 0, Math.PI * 2);
      g.fill();
    }
    imgs.push(c);
  }
  return { imgs, half };
}

export function Globe({ regions, theme, selected, onSelect, hovered = null, onHover, tick, compact = false, paused = false }: GlobeProps) {
  const wrapRef = useRef<HTMLDivElement | null>(null);
  const cvRef = useRef<HTMLCanvasElement | null>(null);
  const wakeRef = useRef<() => void>(() => {});
  const onHoverRef = useRef(onHover);
  onHoverRef.current = onHover;

  const st = useRef({
    lon: (-120 * Math.PI) / 180,
    lat: (18 * Math.PI) / 180,
    cam: { kind: "spin" } as GlobeCamera,
    hover: false,
    visible: true,
    paused,
    w: 0,
    h: 0,
    dpr: 1,
    arcs: [] as Arc[],
    hits: [] as Array<{ code: string; x: number; y: number }>,
    vecs: [] as RegionVec[],
    selected,
    hovered,
    /** the region under the pointer on this globe, reported through onHover */
    pointed: null as string | null,
    labels: new Map<string, LabelState>(),
    textW: new Map<string, number>(),
    fading: false,
    cacheKey: "",
    bgCache: null as HTMLCanvasElement | null,
    sprites: null as { imgs: HTMLCanvasElement[]; half: Float32Array } | null,
    fontStr: "",
    dirty: true
  });

  // Update region unit vectors only when region codes/coords actually change.
  const vecs = st.current.vecs;
  let regChanged = vecs.length !== regions.length;
  if (!regChanged) {
    for (let i = 0; i < regions.length; i++) {
      if (vecs[i].reg.code !== regions[i].code || vecs[i].reg.lat !== regions[i].lat || vecs[i].reg.lon !== regions[i].lon) {
        regChanged = true;
        break;
      }
      vecs[i].reg = regions[i];
    }
  }
  if (regChanged) {
    st.current.vecs = regions.map((reg) => {
      const [x, y, z] = ll2xyz(reg.lat, reg.lon);
      return { reg, x, y, z };
    });
  }
  st.current.selected = selected;
  st.current.hovered = hovered;
  st.current.paused = paused;

  useEffect(() => {
    st.current.cacheKey = "";
    st.current.dirty = true;
    wakeRef.current();
  }, [theme]);

  useEffect(() => {
    st.current.dirty = true;
    wakeRef.current();
  }, [regions, paused, hovered]);

  useEffect(() => {
    if (!selected) {
      if (st.current.cam.kind === "aiming") {
        st.current.cam = st.current.hover || reducedMotion() ? { kind: "paused" } : { kind: "spin" };
      }
      st.current.dirty = true;
      wakeRef.current();
      return;
    }
    const r = st.current.vecs.find((x) => x.reg.code === selected)?.reg;
    if (!r) return;
    st.current.cam = {
      kind: "aiming",
      targetLon: (-(r.lon + 90) * Math.PI) / 180,
      targetLat: Math.max(-0.6, Math.min(0.8, (r.lat * Math.PI) / 180))
    };
    st.current.dirty = true;
    wakeRef.current();
  }, [selected]);

  // Spawn an arc between busy regions on each live tick (paused while hovered so hover truly idles).
  useEffect(() => {
    const s = st.current;
    if (compact || s.hover || s.paused || reducedMotion() || s.arcs.length > 8) return;
    const act = s.vecs
      .filter((v) => v.reg.online > 0 && v.reg.rx + v.reg.tx > 0)
      .sort((a, b) => b.reg.rx + b.reg.tx - (a.reg.rx + a.reg.tx));
    if (act.length < 2) return;
    const a = act[tick % act.length];
    const b = act[(tick + 1 + (tick % Math.max(1, act.length - 1))) % act.length];
    if (a === b) return;
    s.arcs.push({
      fx: a.x, fy: a.y, fz: a.z,
      tx: b.x, ty: b.y, tz: b.z,
      kind: tick % 2 ? "tx" : "rx",
      p: 0,
      sp: 0.54 + Math.random() * 0.24
    });
    wakeRef.current();
  }, [tick, compact]);

  useEffect(() => {
    const wrap = wrapRef.current;
    const cv = cvRef.current;
    if (!wrap || !cv) return;
    const ctx = cv.getContext("2d");
    if (!ctx) return;

    const dots = getDots(compact);
    let raf = 0;
    let lastTs = 0;
    let lastPaint = 0;
    let alive = true;

    const needsContinuousFrames = (): boolean => {
      const s = st.current;
      if (!s.visible || document.hidden || s.paused) return false;
      if (s.arcs.length > 0) return true;
      if (s.cam.kind === "aiming") return true;
      if (s.cam.kind === "spin" && !reducedMotion()) return true;
      return s.fading;
    };

    const draw = (now: number) => {
      raf = 0;
      if (!alive) return;
      const s = st.current;
      if (!s.visible || document.hidden) { lastTs = 0; return; }
      if (s.w === 0 || s.h === 0) syncCanvasSize(cv, s, 2);
      const { w, h, dpr } = s;
      if (!w || !h) return;

      // Idle spin paces at ~25fps (0.3px/frame); drag, aim and traffic arcs run at 60fps.
      const highRate = s.cam.kind === "dragging" || s.cam.kind === "aiming" || s.arcs.length > 0;
      if (!s.dirty && !highRate && lastPaint > 0 && now - lastPaint < IDLE_SPIN_INTERVAL_MS) {
        if (needsContinuousFrames()) raf = requestAnimationFrame(draw);
        return;
      }

      const dt = lastTs > 0 ? Math.min(0.08, Math.max(0, (now - lastTs) / 1000)) : 0;
      lastTs = now;
      lastPaint = now;
      s.dirty = false;

      const pal = getCanvasPalette();
      const cKey = `${w}x${h}@${dpr}:${pal.theme}`;
      if (s.cacheKey !== cKey) {
        s.cacheKey = cKey;
        s.bgCache = buildBgCache(w, h, dpr, compact);
        s.sprites = buildDotSprites(dpr, compact);
        s.fontStr = `500 10.5px ${pal.mono}`;
        s.textW.clear();
      }

      const reduced = reducedMotion();
      if (s.cam.kind === "aiming") {
        let d = s.cam.targetLon - s.lon;
        while (d > Math.PI) d -= Math.PI * 2;
        while (d < -Math.PI) d += Math.PI * 2;
        if (reduced) {
          s.lon = s.cam.targetLon;
          s.lat = s.cam.targetLat;
          s.cam = { kind: "paused" };
        } else {
          const k = 1 - Math.exp(-AIM_RATE_PER_SEC * (dt || 0.016));
          s.lon += d * k;
          s.lat += (s.cam.targetLat - s.lat) * k;
          if (Math.abs(d) < 0.004 && Math.abs(s.cam.targetLat - s.lat) < 0.004) {
            s.lon = s.cam.targetLon;
            s.lat = s.cam.targetLat;
            s.cam = s.hover ? { kind: "paused" } : { kind: "spin" };
          }
        }
      } else if (s.cam.kind === "spin" && !reduced && !s.paused) {
        s.lon += SPIN_RAD_PER_SEC * dt;
      }

      ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
      ctx.clearRect(0, 0, w, h);

      // Blit cached sphere + ground shadow in one drawImage call.
      if (s.bgCache) ctx.drawImage(s.bgCache, 0, 0, w, h);

      const R = Math.min(w, h) * (compact ? 0.48 : 0.45);
      const cx = w / 2, cy = h / 2;
      const cosLon = Math.cos(s.lon), sinLon = Math.sin(s.lon);
      const cosLat = Math.cos(s.lat), sinLat = Math.sin(s.lat);

      // Blit front-hemisphere dots using pre-baked circle sprites (zero ctx.arc path tessellation).
      if (s.sprites) {
        const { imgs, half } = s.sprites;
        for (let i = 0; i < dots.length; i += 3) {
          const vx = dots[i], vy = dots[i + 1], vz = dots[i + 2];
          const x1 = vx * cosLon + vz * sinLon;
          const z1 = -vx * sinLon + vz * cosLon;
          const rz = vy * sinLat + z1 * cosLat;
          if (rz <= 0.02) continue;
          const ry = vy * cosLat - z1 * sinLat;
          const b = Math.min(DOT_BUCKETS - 1, (rz * DOT_BUCKETS) | 0);
          const pad = half[b];
          const sz = pad * 2;
          ctx.drawImage(imgs[b], cx + x1 * R - pad, cy - ry * R - pad, sz, sz);
        }
      }

      // Traffic arcs: short comet tails lifted off the surface.
      for (let i = s.arcs.length - 1; i >= 0; i--) {
        const a = s.arcs[i];
        a.p += a.sp * dt;
        if (a.p >= 1.25) { s.arcs.splice(i, 1); continue; }
        const head = Math.min(1, a.p), tail = Math.max(0, a.p - 0.35);
        ctx.beginPath();
        let open = false;
        for (let k = 0; k <= 14; k++) {
          const t = tail + (head - tail) * (k / 14);
          const lift = 1 + Math.sin(t * Math.PI) * 0.1;
          const vx = a.fx * (1 - t) + a.tx * t;
          const vy = a.fy * (1 - t) + a.ty * t;
          const vz = a.fz * (1 - t) + a.tz * t;
          const inv = lift / (Math.hypot(vx, vy, vz) || 1);
          const ax = vx * inv, ay = vy * inv, az = vz * inv;
          const x1 = ax * cosLon + az * sinLon;
          const z1 = -ax * sinLon + az * cosLon;
          const rz = ay * sinLat + z1 * cosLat;
          if (rz < 0.04) { open = false; continue; }
          const ry = ay * cosLat - z1 * sinLat;
          const px = cx + x1 * R, py = cy - ry * R;
          if (!open) { ctx.moveTo(px, py); open = true; } else ctx.lineTo(px, py);
        }
        ctx.strokeStyle = a.kind === "rx" ? pal.rx : pal.tx;
        ctx.globalAlpha = Math.max(0, Math.min(1, (1.25 - a.p) * 2.5));
        ctx.lineWidth = 1.25;
        ctx.lineCap = "round";
        ctx.stroke();
        ctx.globalAlpha = 1;
      }

      // Region beacons
      s.hits.length = 0;
      if (compact) {
        for (const rv of s.vecs) {
          const x1 = rv.x * cosLon + rv.z * sinLon;
          const z1 = -rv.x * sinLon + rv.z * cosLon;
          const rz = rv.y * sinLat + z1 * cosLat;
          if (rz <= 0.05) continue;
          const ry = rv.y * cosLat - z1 * sinLat;
          ctx.fillStyle = rv.reg.online > 0 ? pal.ok : pal.err;
          ctx.beginPath(); ctx.arc(cx + x1 * R, cy - ry * R, 1.9, 0, Math.PI * 2); ctx.fill();
        }
      } else {
        const bs: Beacon[] = [];
        for (const rv of s.vecs) {
          const x1 = rv.x * cosLon + rv.z * sinLon;
          const z1 = -rv.x * sinLon + rv.z * cosLon;
          const rz = rv.y * sinLat + z1 * cosLat;
          if (rz <= 0.05) continue;
          const ry = rv.y * cosLat - z1 * sinLat;
          const code = rv.reg.code;
          const b: Beacon = {
            reg: rv.reg, x: cx + x1 * R, y: cy - ry * R, rz, x1,
            on: s.selected === code, hov: s.hovered === code, edge: Math.min(1, (rz - 0.05) / 0.12)
          };
          bs.push(b);
          s.hits.push({ code, x: b.x, y: b.y });
        }

        // Halos: one shape per colour, so regions that crowd together glow once instead of stacking rings
        for (const live of [true, false]) {
          ctx.beginPath();
          let any = false;
          for (const b of bs) {
            if ((b.reg.online > 0) !== live) continue;
            const r = (b.on ? 9 : b.hov ? 8 : 6.5) * b.edge;
            ctx.moveTo(b.x + r, b.y);
            ctx.arc(b.x, b.y, r, 0, Math.PI * 2);
            any = true;
          }
          if (!any) continue;
          ctx.fillStyle = live ? pal.ok : pal.err;
          ctx.globalAlpha = 0.26;
          ctx.fill();
        }

        // Dots back to front, each ringed in the sphere's light tone so neighbours stay apart
        bs.sort((a, b) => a.rz - b.rz);
        for (const b of bs) {
          const r = b.on ? 3.6 : b.hov ? 3.4 : 3;
          ctx.globalAlpha = b.edge;
          ctx.fillStyle = pal.globeHi;
          ctx.beginPath(); ctx.arc(b.x, b.y, r + 1.25, 0, Math.PI * 2); ctx.fill();
          ctx.fillStyle = b.reg.online > 0 ? pal.ok : pal.err;
          ctx.beginPath(); ctx.arc(b.x, b.y, r, 0, Math.PI * 2); ctx.fill();
        }
        ctx.globalAlpha = 1;

        // Labels: the selected and pointed-at regions first, then the ones with more nodes, then the
        // ones facing us. Each takes the first free place beside its dot, trying first the side away
        // from its close neighbours so a crowd's labels point outwards, and keeping last frame's place
        // while it stays free; one that finds none is left out (its dot stays) and fades away. No label
        // ever covers another label or a dot that is not its own, the selected one included.
        ctx.font = s.fontStr;
        const textW = (text: string) => {
          let tw = s.textW.get(text);
          if (tw === undefined) { tw = ctx.measureText(text).width; s.textW.set(text, tw); }
          return tw;
        };
        const placed: number[] = [];
        const free = (x: number, y: number, tw: number, self: string): boolean => {
          if (x < 2 || y < 2 || x + tw > w - 2 || y + LABEL_H > h - 2) return false;
          for (let i = 0; i < placed.length; i += 4) {
            if (x < placed[i] + placed[i + 2] + 4 && x + tw + 4 > placed[i] && y < placed[i + 1] + placed[i + 3] + 1 && y + LABEL_H + 1 > placed[i + 1]) return false;
          }
          for (const o of bs) {
            if (o.reg.code !== self && x < o.x + 5 && x + tw > o.x - 5 && y < o.y + 5 && y + LABEL_H > o.y - 5) return false;
          }
          return true;
        };
        const rank = (b: Beacon) => (b.on ? 2 : b.hov ? 1 : 0);
        const want = bs
          .filter((b) => b.on || b.hov || b.rz > 0.3)
          .sort((a, b) => rank(b) - rank(a) || b.reg.nodes.length - a.reg.nodes.length || b.rz - a.rz || (a.reg.code < b.reg.code ? -1 : 1));
        const shown = new Set<string>();
        for (const b of want) {
          const code = b.reg.code;
          const tw = textW(labelText(b.reg));
          const prev = s.labels.get(code);
          let ax = 0, ay = 0;
          for (const o of bs) {
            const dx = b.x - o.x, dy = b.y - o.y, d2 = dx * dx + dy * dy;
            if (o !== b && d2 > 0.01 && d2 < 900) { ax += dx / d2; ay += dy / d2; }
          }
          // A dot on its own keeps its label on the right, unless it sits near the right rim
          const sides = ax === 0 && ay === 0
            ? (b.x1 > 0.5 ? [1, 0, 2, 3] : [0, 1, 2, 3])
            : [0, 1, 2, 3].sort((p, q) => LABEL_DIRS[q][0] * ax + LABEL_DIRS[q][1] * ay - (LABEL_DIRS[p][0] * ax + LABEL_DIRS[p][1] * ay));
          const order = prev && prev.a > 0 ? [prev.pos, ...sides.filter((p) => p !== prev.pos)] : sides;
          // A label the reader asked for (selected or pointed at) may stand further out to find room
          const reach = rank(b) > 0 ? [0, 6, 12, 18, 24] : [0];
          let pos = -1;
          let ext = 0;
          search: for (const e of reach) {
            for (const p of order) {
              const [x, y] = labelBox(b, p, tw, e);
              if (free(x, y, tw, code)) { pos = p; ext = e; break search; }
            }
          }
          if (pos < 0) continue;
          const [x, y] = labelBox(b, pos, tw, ext);
          placed.push(x, y, tw, LABEL_H);
          shown.add(code);
          if (prev) { prev.pos = pos; prev.ext = ext; }
          else s.labels.set(code, { pos, ext, a: 0 });
        }

        const byCode = new Map(bs.map((b) => [b.reg.code, b]));
        const step = reduced ? 1 : dt / LABEL_FADE_S;
        let fading = false;
        const drawn: LabelRect[] = [];
        ctx.fillStyle = pal.ink2;
        ctx.textAlign = "left";
        ctx.textBaseline = "middle";
        for (const [code, ls] of s.labels) {
          const b = byCode.get(code);
          if (!b) { s.labels.delete(code); continue; }
          const target = shown.has(code) ? 1 : 0;
          const text = labelText(b.reg);
          const tw = textW(text);
          const [x, y] = labelBox(b, ls.pos, tw, ls.ext);
          // A label losing its place fades out where it was, unless a label that kept or won a
          // place now stands there: then it goes at once rather than print over it
          if (target === 0 && !free(x, y, tw, code)) ls.a = 0;
          ls.a = target > ls.a ? Math.min(1, ls.a + step) : Math.max(0, ls.a - step);
          if (ls.a !== target) fading = true;
          if (ls.a <= 0) { if (target === 0) s.labels.delete(code); continue; }
          const strong = b.on || b.hov;
          const face = strong ? b.edge : Math.min(1, Math.max(0, (b.rz - 0.3) / 0.15));
          const alpha = ls.a * face * (strong ? 1 : 0.55 + b.rz * 0.4);
          if (alpha <= 0) continue;
          ctx.globalAlpha = alpha;
          ctx.fillText(text, x, y + LABEL_H / 2 + 0.5);
          drawn.push({ code, x, y, w: tw, h: LABEL_H });
        }
        ctx.globalAlpha = 1;
        s.fading = fading;
        (cv as LabelledCanvas).globeLabels = { labels: drawn, dots: bs.map((b) => ({ code: b.reg.code, x: b.x, y: b.y })) };
      }

      if (needsContinuousFrames()) {
        raf = requestAnimationFrame(draw);
      } else {
        lastTs = 0;
      }
    };

    const wake = () => {
      if (!alive || raf) return;
      if (!st.current.visible || document.hidden) return;
      raf = requestAnimationFrame(draw);
    };
    wakeRef.current = wake;

    syncCanvasSize(cv, st.current, 2);
    const ro = new ResizeObserver(() => {
      if (syncCanvasSize(cv, st.current, 2)) {
        st.current.cacheKey = "";
        st.current.dirty = true;
        wake();
      }
    });
    ro.observe(cv);

    const io = new IntersectionObserver((entries) => {
      st.current.visible = entries[0]?.isIntersecting ?? true;
      if (st.current.visible) { st.current.dirty = true; wake(); }
      else if (raf) { cancelAnimationFrame(raf); raf = 0; lastTs = 0; }
    });
    io.observe(wrap);

    const onVis = () => {
      if (document.hidden) {
        if (raf) { cancelAnimationFrame(raf); raf = 0; lastTs = 0; }
      } else {
        st.current.dirty = true;
        wake();
      }
    };
    document.addEventListener("visibilitychange", onVis);

    wake();
    return () => {
      alive = false;
      wakeRef.current = () => {};
      if (raf) cancelAnimationFrame(raf);
      ro.disconnect();
      io.disconnect();
      document.removeEventListener("visibilitychange", onVis);
    };
  }, [compact]);

  if (compact) {
    return <span class="globe-s" ref={wrapRef as never}><canvas ref={cvRef} aria-hidden="true" /></span>;
  }

  /** Reports the region under the pointer, if it changed; the pointer turns into a hand over a dot. */
  const point = (code: string | null) => {
    const s = st.current;
    if (s.pointed === code) return;
    s.pointed = code;
    wrapRef.current?.classList.toggle("pt", code !== null);
    onHoverRef.current?.(code);
  };

  return (
    <div
      class="globe"
      ref={wrapRef}
      onPointerEnter={() => {
        const s = st.current;
        s.hover = true;
        if (s.cam.kind === "spin") s.cam = { kind: "paused" };
      }}
      onPointerLeave={() => {
        const s = st.current;
        s.hover = false;
        point(null);
        if (s.cam.kind === "paused") {
          s.cam = { kind: "spin" };
          wakeRef.current();
        }
      }}
      onPointerDown={(e) => {
        const s = st.current;
        s.cam = { kind: "dragging", pointerId: e.pointerId, lastX: e.clientX, lastY: e.clientY, moved: 0 };
        (e.currentTarget as HTMLElement).setPointerCapture(e.pointerId);
        s.dirty = true;
        wakeRef.current();
      }}
      onPointerMove={(e) => {
        const s = st.current;
        if (s.cam.kind !== "dragging") {
          // Not dragging: find the dot under the pointer, if any
          const cv = cvRef.current;
          if (!cv || e.pointerType === "touch") return;
          const rc = cv.getBoundingClientRect();
          const x = e.clientX - rc.left, y = e.clientY - rc.top;
          let best: string | null = null;
          let bd = HOVER_HIT_PX;
          for (const hit of s.hits) {
            const d = Math.hypot(x - hit.x, y - hit.y);
            if (d <= bd) { bd = d; best = hit.code; }
          }
          point(best);
          return;
        }
        if (s.cam.pointerId !== e.pointerId) return;
        if (s.cam.moved > 5) point(null);
        const dx = e.clientX - s.cam.lastX;
        const dy = e.clientY - s.cam.lastY;
        s.cam.moved += Math.abs(dx) + Math.abs(dy);
        s.lon += dx * 0.007;
        s.lat = Math.max(-0.9, Math.min(0.9, s.lat + dy * 0.007));
        s.cam.lastX = e.clientX;
        s.cam.lastY = e.clientY;
        s.dirty = true;
        wakeRef.current();
      }}
      onPointerUp={(e) => {
        const s = st.current;
        if (s.cam.kind !== "dragging") return;
        const moved = s.cam.moved;
        s.cam = s.hover ? { kind: "paused" } : { kind: "spin" };
        s.dirty = true;
        wakeRef.current();
        if (moved > 5 || !cvRef.current) return;
        const rc = cvRef.current.getBoundingClientRect();
        const x = e.clientX - rc.left, y = e.clientY - rc.top;
        let best: { code: string; d: number } | null = null;
        for (const h of s.hits) {
          const d = Math.hypot(x - h.x, y - h.y);
          if (d <= 16 && (!best || d < best.d)) best = { code: h.code, d };
        }
        if (best) onSelect(s.selected === best.code ? null : best.code);
      }}
      onPointerCancel={() => {
        const s = st.current;
        if (s.cam.kind === "dragging") {
          s.cam = s.hover ? { kind: "paused" } : { kind: "spin" };
          wakeRef.current();
        }
      }}
    >
      <canvas ref={cvRef} aria-label={board().globe} role="img" />
    </div>
  );
}
