import { useEffect, useRef } from "preact/hooks";
import type { NodeState, ThemeId } from "../types";
import { isLand, releaseLandMask } from "../landmask";
import { reducedMotion } from "./Num";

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

function ll2xyz(lat: number, lon: number): [number, number, number] {
  const phi = ((90 - lat) * Math.PI) / 180;
  const th = ((lon + 180) * Math.PI) / 180;
  return [-Math.sin(phi) * Math.cos(th), Math.cos(phi), Math.sin(phi) * Math.sin(th)];
}

/** Lazy packed [x, y, z, ...] dot lattices built on first Globe mount; frees the 2 KiB landmask right after. */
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

interface Palette {
  hi: string;
  lo: string;
  dot: string;
  dotStroke: string;
  dotFills: string[];
  shadow0: string;
  shadow1: string;
  ok: string;
  err: string;
  rx: string;
  tx: string;
  ink2: string;
  mono: string;
}

function readPalette(): Palette {
  const cs = getComputedStyle(document.documentElement);
  const g = (k: string) => cs.getPropertyValue(k).trim();
  const dot = g("--globe-dot");
  const dotFills: string[] = [];
  for (let b = 0; b < DOT_BUCKETS; b++) {
    const zMid = (b + 0.5) / DOT_BUCKETS;
    dotFills.push(`rgba(${dot}, ${(0.12 + zMid * 0.55).toFixed(3)})`);
  }
  return {
    hi: g("--globe-hi"),
    lo: g("--globe-lo"),
    dot,
    dotStroke: `rgba(${dot}, 0.10)`,
    dotFills,
    shadow0: `rgba(${dot}, 0.10)`,
    shadow1: `rgba(${dot}, 0)`,
    ok: g("--ok"),
    err: g("--err"),
    rx: g("--rx"),
    tx: g("--tx"),
    ink2: g("--ink-2"),
    mono: g("--mono")
  };
}

interface RegionVec { reg: RegionSummary; x: number; y: number; z: number; }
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
  /** bumps when a new live sample arrives; used to spawn traffic arcs */
  tick: number;
  /** thumbnail: no labels, arcs or pointer handling, just a slowly turning globe with beacons */
  compact?: boolean;
}

const SPIN_RAD_PER_SEC = 0.066; // matches 0.0011 rad/frame @ 60Hz
const AIM_RATE_PER_SEC = 4.3;

export function Globe({ regions, theme, selected, onSelect, tick, compact = false }: GlobeProps) {
  const wrapRef = useRef<HTMLDivElement | null>(null);
  const cvRef = useRef<HTMLCanvasElement | null>(null);
  const wakeRef = useRef<() => void>(() => {});

  const st = useRef({
    lon: (-120 * Math.PI) / 180,
    lat: (18 * Math.PI) / 180,
    cam: { kind: "spin" } as GlobeCamera,
    hover: false,
    visible: true,
    w: 0,
    h: 0,
    dpr: 1,
    arcs: [] as Arc[],
    hits: [] as Array<{ code: string; x: number; y: number }>,
    vecs: [] as RegionVec[],
    selected,
    pal: null as Palette | null,
    bodyGrad: null as CanvasGradient | null,
    shadowGrad: null as CanvasGradient | null,
    gradKey: ""
  });

  // Precompute region unit vectors once whenever regions change instead of 60 times/sec.
  st.current.vecs = regions.map((reg) => {
    const [x, y, z] = ll2xyz(reg.lat, reg.lon);
    return { reg, x, y, z };
  });
  st.current.selected = selected;

  useEffect(() => {
    st.current.pal = null;
    st.current.gradKey = "";
    wakeRef.current();
  }, [theme]);

  useEffect(() => {
    wakeRef.current();
  }, [regions]);

  // Aim at the selected region.
  useEffect(() => {
    if (!selected) {
      if (st.current.cam.kind === "aiming") {
        st.current.cam = st.current.hover || reducedMotion() ? { kind: "paused" } : { kind: "spin" };
      }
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
    wakeRef.current();
  }, [selected]);

  // Spawn an arc between busy regions on each live tick.
  useEffect(() => {
    if (compact || reducedMotion() || st.current.arcs.length > 10) return;
    const act = st.current.vecs
      .filter((v) => v.reg.online > 0 && v.reg.rx + v.reg.tx > 0)
      .sort((a, b) => b.reg.rx + b.reg.tx - (a.reg.rx + a.reg.tx));
    if (act.length < 2) return;
    const a = act[tick % act.length];
    const b = act[(tick + 1 + (tick % Math.max(1, act.length - 1))) % act.length];
    if (a === b) return;
    const kind = tick % 2 ? "tx" : "rx";
    st.current.arcs.push({
      fx: a.x, fy: a.y, fz: a.z,
      tx: b.x, ty: b.y, tz: b.z,
      kind, p: 0, sp: 0.54 + Math.random() * 0.24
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
    const dotCount = dots.length / 3;
    // Scratch buffers for bucketed dot drawing: zero allocations per frame.
    const bucketCoords: Float32Array[] = Array.from({ length: DOT_BUCKETS }, () => new Float32Array(dotCount * 2));
    const bucketLen = new Int32Array(DOT_BUCKETS);
    const bucketRadii = new Float32Array(DOT_BUCKETS);
    for (let b = 0; b < DOT_BUCKETS; b++) {
      const zMid = (b + 0.5) / DOT_BUCKETS;
      bucketRadii[b] = compact ? 0.5 + zMid * 0.45 : 0.7 + zMid * 0.85;
    }

    let raf = 0;
    let lastTs = 0;
    let alive = true;

    const syncSize = () => {
      const s = st.current;
      const w = cv.clientWidth;
      const h = cv.clientHeight;
      const dpr = Math.min(window.devicePixelRatio || 1, 2);
      if (w > 0 && h > 0 && (w !== s.w || h !== s.h || dpr !== s.dpr)) {
        s.w = w;
        s.h = h;
        s.dpr = dpr;
        cv.width = Math.round(w * dpr);
        cv.height = Math.round(h * dpr);
        s.gradKey = "";
      }
    };

    const needsContinuousFrames = (): boolean => {
      const s = st.current;
      if (!s.visible || document.hidden) return false;
      if (s.arcs.length > 0) return true;
      if (s.cam.kind === "aiming") return true;
      if (s.cam.kind === "spin" && !reducedMotion()) return true;
      return false;
    };

    const draw = (now: number) => {
      raf = 0;
      if (!alive) return;
      const s = st.current;
      if (!s.visible || document.hidden) { lastTs = 0; return; }
      if (s.w === 0 || s.h === 0) syncSize();
      const { w, h, dpr } = s;
      if (!w || !h) return;

      const dt = lastTs > 0 ? Math.min(0.05, Math.max(0, (now - lastTs) / 1000)) : 0;
      lastTs = now;

      if (!s.pal) s.pal = readPalette();
      const P = s.pal;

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
      } else if (s.cam.kind === "spin" && !reduced) {
        s.lon += SPIN_RAD_PER_SEC * dt;
      }

      ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
      ctx.clearRect(0, 0, w, h);

      const R = Math.min(w, h) * (compact ? 0.48 : 0.45);
      const cx = w / 2;
      const cy = h / 2;

      const gKey = `${w}x${h}:${P.hi}:${P.lo}:${P.dot}`;
      if (s.gradKey !== gKey) {
        s.gradKey = gKey;
        const body = ctx.createRadialGradient(cx - R * 0.38, cy - R * 0.42, R * 0.05, cx, cy, R);
        body.addColorStop(0, P.hi);
        body.addColorStop(1, P.lo);
        s.bodyGrad = body;
        if (!compact) {
          const sh = ctx.createRadialGradient(cx, cy + R * 0.96, 0, cx, cy + R * 0.96, R * 0.9);
          sh.addColorStop(0, P.shadow0);
          sh.addColorStop(1, P.shadow1);
          s.shadowGrad = sh;
        }
      }

      if (!compact && s.shadowGrad) {
        ctx.fillStyle = s.shadowGrad;
        ctx.beginPath();
        ctx.ellipse(cx, cy + R * 0.98, R * 0.85, R * 0.12, 0, 0, Math.PI * 2);
        ctx.fill();
      }

      if (s.bodyGrad) {
        ctx.fillStyle = s.bodyGrad;
        ctx.beginPath();
        ctx.arc(cx, cy, R, 0, Math.PI * 2);
        ctx.fill();
        ctx.strokeStyle = P.dotStroke;
        ctx.lineWidth = 1;
        ctx.stroke();
      }

      // Hoist rotation trigonometry once per frame (instead of 1,639× per frame).
      const cosLon = Math.cos(s.lon), sinLon = Math.sin(s.lon);
      const cosLat = Math.cos(s.lat), sinLat = Math.sin(s.lat);

      // Bucket front-hemisphere land dots into 6 depth layers -> 6 fill() calls total.
      bucketLen.fill(0);
      for (let i = 0; i < dots.length; i += 3) {
        const vx = dots[i], vy = dots[i + 1], vz = dots[i + 2];
        const x1 = vx * cosLon + vz * sinLon;
        const z1 = -vx * sinLon + vz * cosLon;
        const rz = vy * sinLat + z1 * cosLat;
        if (rz <= 0.02) continue;
        const ry = vy * cosLat - z1 * sinLat;
        const b = Math.min(DOT_BUCKETS - 1, Math.floor(rz * DOT_BUCKETS));
        const off = bucketLen[b];
        const arr = bucketCoords[b];
        arr[off] = cx + x1 * R;
        arr[off + 1] = cy - ry * R;
        bucketLen[b] = off + 2;
      }

      for (let b = 0; b < DOT_BUCKETS; b++) {
        const len = bucketLen[b];
        if (len === 0) continue;
        const arr = bucketCoords[b];
        const rad = bucketRadii[b];
        ctx.fillStyle = P.dotFills[b];
        ctx.beginPath();
        for (let j = 0; j < len; j += 2) {
          const px = arr[j], py = arr[j + 1];
          ctx.moveTo(px + rad, py);
          ctx.arc(px, py, rad, 0, Math.PI * 2);
        }
        ctx.fill();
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
        ctx.strokeStyle = a.kind === "rx" ? P.rx : P.tx;
        ctx.globalAlpha = Math.max(0, Math.min(1, (1.25 - a.p) * 2.5));
        ctx.lineWidth = 1.25;
        ctx.lineCap = "round";
        ctx.stroke();
        ctx.globalAlpha = 1;
      }

      // Region beacons
      s.hits.length = 0;
      ctx.font = `500 10.5px ${P.mono}`;
      ctx.textBaseline = "middle";
      for (const rv of s.vecs) {
        const x1 = rv.x * cosLon + rv.z * sinLon;
        const z1 = -rv.x * sinLon + rv.z * cosLon;
        const rz = rv.y * sinLat + z1 * cosLat;
        if (rz <= 0.05) continue;
        const ry = rv.y * cosLat - z1 * sinLat;
        const x = cx + x1 * R, y = cy - ry * R;
        const reg = rv.reg;
        const col = reg.online > 0 ? P.ok : P.err;
        const on = s.selected === reg.code;
        ctx.fillStyle = col;
        if (compact) {
          ctx.beginPath(); ctx.arc(x, y, 1.9, 0, Math.PI * 2); ctx.fill();
          continue;
        }
        s.hits.push({ code: reg.code, x, y });
        ctx.globalAlpha = 0.18 + rz * 0.22;
        ctx.beginPath(); ctx.arc(x, y, on ? 9 : 6.5, 0, Math.PI * 2); ctx.fill();
        ctx.globalAlpha = 1;
        ctx.beginPath(); ctx.arc(x, y, on ? 3.6 : 3, 0, Math.PI * 2); ctx.fill();
        if (on || reg.nodes.length > 1 || rz > 0.55) {
          ctx.fillStyle = P.ink2;
          ctx.globalAlpha = on ? 1 : 0.55 + rz * 0.4;
          const flip = x1 > 0.5;
          const off = on ? 14 : 11;
          ctx.textAlign = flip ? "right" : "left";
          ctx.fillText(reg.nodes.length > 1 ? `${reg.code} ${reg.nodes.length}` : reg.code, flip ? x - off : x + off, y + 0.5);
          ctx.textAlign = "left";
          ctx.globalAlpha = 1;
        }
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

    syncSize();
    const ro = new ResizeObserver(() => { syncSize(); wake(); });
    ro.observe(cv);

    const io = new IntersectionObserver((entries) => {
      st.current.visible = entries[0]?.isIntersecting ?? true;
      if (st.current.visible) wake();
      else if (raf) { cancelAnimationFrame(raf); raf = 0; lastTs = 0; }
    });
    io.observe(wrap);

    const onVis = () => {
      if (document.hidden) {
        if (raf) { cancelAnimationFrame(raf); raf = 0; lastTs = 0; }
      } else {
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
        if (s.cam.kind === "paused") {
          s.cam = { kind: "spin" };
          wakeRef.current();
        }
      }}
      onPointerDown={(e) => {
        const s = st.current;
        s.cam = { kind: "dragging", pointerId: e.pointerId, lastX: e.clientX, lastY: e.clientY, moved: 0 };
        (e.currentTarget as HTMLElement).setPointerCapture(e.pointerId);
        wakeRef.current();
      }}
      onPointerMove={(e) => {
        const s = st.current;
        if (s.cam.kind !== "dragging" || s.cam.pointerId !== e.pointerId) return;
        const dx = e.clientX - s.cam.lastX;
        const dy = e.clientY - s.cam.lastY;
        s.cam.moved += Math.abs(dx) + Math.abs(dy);
        s.lon += dx * 0.007;
        s.lat = Math.max(-0.9, Math.min(0.9, s.lat + dy * 0.007));
        s.cam.lastX = e.clientX;
        s.cam.lastY = e.clientY;
        wakeRef.current();
      }}
      onPointerUp={(e) => {
        const s = st.current;
        if (s.cam.kind !== "dragging") return;
        const moved = s.cam.moved;
        s.cam = s.hover ? { kind: "paused" } : { kind: "spin" };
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
      <canvas ref={cvRef} aria-label="节点地理分布，拖动旋转，点击标记筛选地区" role="img" />
    </div>
  );
}
