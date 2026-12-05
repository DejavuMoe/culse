import { useEffect, useRef, useState } from "preact/hooks";
import type { NodeState } from "../types";
import { fmtRate } from "../format";

interface GlobeProps {
  nodes: NodeState[];
  open: boolean;
  selectedRegion: string;
  onToggleOpen: () => void;
  onSelectRegion: (code: string) => void;
  onOpenNode: (id: string) => void;
  geoipMode?: string;
}

const LAND_PATCHES: Array<[number, number, number, number]> = [
  [50, 70, -165, -62], [30, 50, -125, -70], [18, 32, -112, -82], [10, 20, -94, -78], [60, 78, -55, -20],
  [-5, 11, -78, -48], [-22, -4, -75, -36], [-40, -21, -72, -52], [-54, -39, -73, -64],
  [43, 60, -9, 32], [58, 70, 5, 36], [36, 44, -9, 28],
  [15, 35, -16, 36], [0, 16, -15, 48], [-18, 1, 10, 40], [-34, -17, 16, 33],
  [45, 70, 36, 142], [25, 46, 38, 128], [10, 26, 70, 122], [18, 30, 42, 60],
  [31, 44, 130, 145], [0, 12, 98, 126], [-8, 2, 105, 140],
  [-35, -14, 114, 152], [-45, -35, 166, 178]
];

function isLand(lat: number, lon: number): boolean {
  for (const [a, b, c, d] of LAND_PATCHES) {
    if (lat >= a && lat <= b && lon >= c && lon <= d) {
      const n = Math.sin(lat * 0.37 + lon * 0.19) * Math.cos(lon * 0.23 - lat * 0.13);
      const edge = Math.min(lat - a, b - lat, lon - c, d - lon);
      if (edge > 2.8 || n > -0.22) return true;
    }
  }
  return false;
}

interface Vec3 { x: number; y: number; z: number; }
const DOTS: Vec3[] = [];
for (let lat = -72; lat <= 78; lat += 4.0) {
  const step = Math.max(4.4, 4.4 / Math.max(0.22, Math.cos((lat * Math.PI) / 180)));
  for (let lon = -180; lon < 180; lon += step) {
    if (isLand(lat, lon)) {
      const phi = ((90 - lat) * Math.PI) / 180;
      const theta = ((lon + 180) * Math.PI) / 180;
      DOTS.push({
        x: -Math.sin(phi) * Math.cos(theta),
        y: Math.cos(phi),
        z: Math.sin(phi) * Math.sin(theta)
      });
    }
  }
}

function ll2v(lat: number, lon: number): Vec3 {
  const phi = ((90 - lat) * Math.PI) / 180;
  const theta = ((lon + 180) * Math.PI) / 180;
  return { x: -Math.sin(phi) * Math.cos(theta), y: Math.cos(phi), z: Math.sin(phi) * Math.sin(theta) };
}

function rotV(v: Vec3, lon: number, lat: number): Vec3 {
  const cy = Math.cos(lon), sy = Math.sin(lon);
  const x1 = v.x * cy + v.z * sy;
  const z1 = -v.x * sy + v.z * cy;
  const cx = Math.cos(lat), sx = Math.sin(lat);
  return { x: x1, y: v.y * cx - z1 * sx, z: v.y * sx + z1 * cx };
}

interface RegionSummary {
  code: string;
  name: string;
  lat: number;
  lon: number;
  nodes: NodeState[];
  rx: number;
  tx: number;
}

interface Pulse {
  from: Vec3;
  to: Vec3;
  kind: "rx" | "tx";
  p: number;
  sp: number;
}

export function Globe({
  nodes,
  open,
  selectedRegion,
  onToggleOpen,
  onSelectRegion,
  onOpenNode,
  geoipMode
}: GlobeProps) {
  const canvasRef = useRef<HTMLCanvasElement | null>(null);
  const wrapRef = useRef<HTMLDivElement | null>(null);
  const [focusCode, setFocusCode] = useState<string>("");

  const regionMap = new Map<string, RegionSummary>();
  for (const n of nodes) {
    if (!n.region || n.lat === undefined || n.lon === undefined) continue;
    let cur = regionMap.get(n.region);
    if (!cur) {
      cur = { code: n.region, name: n.region_name || n.region, lat: n.lat, lon: n.lon, nodes: [], rx: 0, tx: 0 };
      regionMap.set(n.region, cur);
    }
    cur.nodes.push(n);
    cur.rx += n.rx_bps || 0;
    cur.tx += n.tx_bps || 0;
  }
  const regions = [...regionMap.values()].sort((a, b) => b.rx + b.tx - (a.rx + a.tx));

  const stateRef = useRef({
    rotLon: (-18 * Math.PI) / 180,
    rotLat: (24 * Math.PI) / 180,
    targetLon: null as number | null,
    targetLat: null as number | null,
    dragging: false,
    hovering: false,
    inView: true,
    lx: 0,
    ly: 0,
    pulses: [] as Pulse[],
    beacons: [] as Array<{ code: string; x: number; y: number }>,
    regions: regions,
    selectedRegion: selectedRegion,
    focusCode: focusCode
  });

  stateRef.current.regions = regions;
  stateRef.current.selectedRegion = selectedRegion;
  stateRef.current.focusCode = focusCode;

  // Trigger real-time traffic arcs when nodes carry active RX/TX throughput
  useEffect(() => {
    const active = regions.filter((r) => r.rx + r.tx > 0);
    if (active.length < 2) return;
    const st = stateRef.current;
    for (let i = 0; i < Math.min(3, active.length); i++) {
      const a = active[i];
      const b = active[(i + 1) % active.length];
      if (a.rx > 0) {
        st.pulses.push({ from: ll2v(b.lat, b.lon), to: ll2v(a.lat, a.lon), kind: "rx", p: 0, sp: 0.017 });
      }
      if (a.tx > 0) {
        st.pulses.push({ from: ll2v(a.lat, a.lon), to: ll2v(b.lat, b.lon), kind: "tx", p: 0, sp: 0.015 });
      }
    }
    if (st.pulses.length > 20) st.pulses.splice(0, st.pulses.length - 20);
  }, [nodes]);

  const aimRegion = (code: string) => {
    const r = regionMap.get(code);
    if (!r) return;
    stateRef.current.targetLon = (-(r.lon + 90) * Math.PI) / 180;
    stateRef.current.targetLat = Math.max(-0.65, Math.min(0.85, (r.lat * Math.PI) / 180));
  };

  useEffect(() => {
    if (!open) return;
    const el = wrapRef.current;
    const obs = el
      ? new IntersectionObserver((ents) => {
          stateRef.current.inView = ents[0]?.isIntersecting ?? true;
        })
      : null;
    if (el && obs) obs.observe(el);

    const reducedMotion = window.matchMedia("(prefers-reduced-motion: reduce)").matches;
    let raf = 0;

    const draw = () => {
      raf = requestAnimationFrame(draw);
      const cv = canvasRef.current;
      const st = stateRef.current;
      if (!cv || !st.inView || document.hidden) return;

      const dpr = Math.min(window.devicePixelRatio || 1, window.innerWidth < 768 ? 1.5 : 2);
      const cw = cv.clientWidth || 420;
      const ch = cv.clientHeight || 330;
      if (cv.width !== Math.round(cw * dpr) || cv.height !== Math.round(ch * dpr)) {
        cv.width = Math.round(cw * dpr);
        cv.height = Math.round(ch * dpr);
      }

      const ctx = cv.getContext("2d");
      if (!ctx) return;
      ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
      ctx.clearRect(0, 0, cw, ch);

      if (st.targetLon !== null && st.targetLat !== null && !st.dragging) {
        let dl = st.targetLon - st.rotLon;
        while (dl > Math.PI) dl -= Math.PI * 2;
        while (dl < -Math.PI) dl += Math.PI * 2;
        st.rotLon += dl * 0.08;
        st.rotLat += (st.targetLat - st.rotLat) * 0.08;
        if (Math.abs(dl) < 0.008 && Math.abs(st.targetLat - st.rotLat) < 0.008) {
          st.targetLon = null;
          st.targetLat = null;
        }
      } else if (!st.dragging && !st.hovering && !reducedMotion) {
        st.rotLon += 0.0016;
      }

      const rootEl = cv.closest(".culse-app") as HTMLElement | null;
      const cs = getComputedStyle(rootEl || document.documentElement);
      const ac = cs.getPropertyValue("--ac").trim() || "#8fdc9c";
      const acRgb = cs.getPropertyValue("--ac-rgb").trim() || "143,220,156";
      const s2 = cs.getPropertyValue("--s2").trim() || "#d6cf98";
      const s3 = cs.getPropertyValue("--s3").trim() || "#6bbfae";
      const err = cs.getPropertyValue("--err").trim() || "#e07b6b";

      const cx = cw * 0.44;
      const cy = ch * 0.5;
      const R = Math.min(cw * 0.36, ch * 0.41);

      // Crosshair reticle
      ctx.strokeStyle = `rgba(${acRgb}, 0.08)`;
      ctx.lineWidth = 1;
      ctx.beginPath();
      ctx.moveTo(cx - R - 18, cy); ctx.lineTo(cx + R + 18, cy);
      ctx.moveTo(cx, cy - R - 14); ctx.lineTo(cx, cy + R + 14);
      ctx.stroke();

      // Rim
      ctx.strokeStyle = `rgba(${acRgb}, 0.28)`;
      ctx.beginPath(); ctx.arc(cx, cy, R, 0, Math.PI * 2); ctx.stroke();

      // Land dot matrix
      for (let i = 0; i < DOTS.length; i++) {
        const r = rotV(DOTS[i], st.rotLon, st.rotLat);
        const sx = cx + r.x * R;
        const sy = cy - r.y * R;
        if (r.z > 0) {
          ctx.fillStyle = `rgba(${acRgb}, ${(0.2 + r.z * 0.5).toFixed(2)})`;
          ctx.fillRect(sx - 1, sy - 1, 2, 2);
        } else {
          ctx.fillStyle = `rgba(${acRgb}, 0.06)`;
          ctx.fillRect(sx - 0.7, sy - 0.7, 1.4, 1.4);
        }
      }

      // Live RX/TX traffic arcs
      for (let i = st.pulses.length - 1; i >= 0; i--) {
        const p = st.pulses[i];
        p.p += p.sp;
        if (p.p >= 1) { st.pulses.splice(i, 1); continue; }
        const t0 = Math.max(0, p.p - 0.25);
        ctx.beginPath();
        let started = false;
        let hx = 0, hy = 0, hv = false;
        for (let s = 0; s <= 10; s++) {
          const t = t0 + (p.p - t0) * (s / 10);
          const lift = 1 + Math.sin(t * Math.PI) * 0.16;
          const vx = p.from.x * (1 - t) + p.to.x * t;
          const vy = p.from.y * (1 - t) + p.to.y * t;
          const vz = p.from.z * (1 - t) + p.to.z * t;
          const l = Math.hypot(vx, vy, vz) || 1;
          const rv = rotV({ x: (vx / l) * lift, y: (vy / l) * lift, z: (vz / l) * lift }, st.rotLon, st.rotLat);
          if (rv.z > -0.1) {
            const px = cx + rv.x * R, py = cy - rv.y * R;
            if (!started) { ctx.moveTo(px, py); started = true; } else ctx.lineTo(px, py);
            if (s === 10) { hx = px; hy = py; hv = true; }
          }
        }
        ctx.strokeStyle = p.kind === "rx" ? s3 : s2;
        ctx.lineWidth = 1.4;
        ctx.stroke();
        if (hv) {
          ctx.fillStyle = p.kind === "rx" ? s3 : s2;
          ctx.fillRect(hx - 2, hy - 2, 4, 4);
        }
      }

      // Beacons
      st.beacons = [];
      for (const reg of st.regions) {
        const rv = rotV(ll2v(reg.lat, reg.lon), st.rotLon, st.rotLat);
        if (rv.z <= -0.05) continue;
        const sx = cx + rv.x * R;
        const sy = cy - rv.y * R;
        const up = reg.nodes.some((n) => n.online);
        const sel = st.selectedRegion === reg.code || st.focusCode === reg.code;
        st.beacons.push({ code: reg.code, x: sx, y: sy });

        ctx.strokeStyle = up ? ac : err;
        ctx.lineWidth = sel ? 1.6 : 1;
        ctx.strokeRect(sx - 4.5, sy - 4.5, 9, 9);
        ctx.fillStyle = up ? ac : err;
        ctx.fillRect(sx - 2, sy - 2, 4, 4);

        const lbl = `${reg.code} ${reg.name}${reg.nodes.length > 1 ? "·" + reg.nodes.length : ""}`;
        ctx.font = "10.5px ui-monospace, Consolas, monospace";
        const tw = ctx.measureText(lbl).width;
        const lx = sx + 8, ly = sy - 8;
        ctx.fillStyle = "rgba(10,11,10,0.88)";
        ctx.strokeStyle = sel ? ac : `rgba(${acRgb}, 0.25)`;
        ctx.fillRect(lx, ly, tw + 8, 16);
        ctx.strokeRect(lx, ly, tw + 8, 16);
        ctx.fillStyle = sel ? "#ffffff" : "#cfd8cc";
        ctx.fillText(lbl, lx + 4, ly + 11.5);
      }
    };

    raf = requestAnimationFrame(draw);
    return () => {
      cancelAnimationFrame(raf);
      obs?.disconnect();
    };
  }, [open]);

  const activePopover =
    regionMap.get(focusCode) ||
    (selectedRegion !== "ALL" ? regionMap.get(selectedRegion) : undefined) ||
    regions[0];

  return (
    <section class={`pn tk blk gw${open ? "" : " closed"}`} ref={wrapRef}>
      <div class="g-bar">
        <span class="led on" />
        <span>TOPOLOGY · DOT MATRIX</span>
        {geoipMode ? <span class="tg">GEOIP: {geoipMode.toUpperCase()}</span> : null}
        <div class="r">
          {selectedRegion !== "ALL" ? (
            <button class="b on" onClick={() => onSelectRegion("ALL")}>
              清除地区 ({selectedRegion})
            </button>
          ) : null}
          <button class="b" onClick={onToggleOpen}>
            {open ? "收起地球 [-]" : "展开地球 [+]"}
          </button>
        </div>
      </div>

      <div class="g-body">
        <div
          class="gpane"
          onMouseEnter={() => { stateRef.current.hovering = true; }}
          onMouseLeave={() => { stateRef.current.hovering = false; stateRef.current.dragging = false; }}
          onPointerDown={(e) => {
            stateRef.current.dragging = true;
            stateRef.current.targetLon = null;
            stateRef.current.lx = e.clientX;
            stateRef.current.ly = e.clientY;
          }}
          onPointerMove={(e) => {
            if (!stateRef.current.dragging) return;
            stateRef.current.rotLon += (e.clientX - stateRef.current.lx) * 0.008;
            stateRef.current.rotLat = Math.max(-0.9, Math.min(0.9, stateRef.current.rotLat + (e.clientY - stateRef.current.ly) * 0.008));
            stateRef.current.lx = e.clientX;
            stateRef.current.ly = e.clientY;
          }}
          onPointerUp={() => { stateRef.current.dragging = false; }}
          onClick={(e) => {
            const cv = canvasRef.current;
            if (!cv) return;
            const rc = cv.getBoundingClientRect();
            const x = e.clientX - rc.left, y = e.clientY - rc.top;
            for (const b of stateRef.current.beacons) {
              if (Math.hypot(x - b.x, y - b.y) <= 18) {
                setFocusCode(b.code);
                aimRegion(b.code);
                return;
              }
            }
          }}
        >
          <canvas ref={canvasRef} />
          {activePopover ? (
            <div class="gpop">
              <div class="gpop-h">
                <span class="rc">{activePopover.code}</span>
                <strong>{activePopover.name}</strong>
                <span class="t3" style={{ marginLeft: "auto" }}>{activePopover.nodes.length} 节点</span>
              </div>
              {activePopover.nodes.slice(0, 3).map((n) => (
                <div class="gpop-r" key={n.id} onClick={(e) => { e.stopPropagation(); onOpenNode(n.id); }}>
                  <div style={{ display: "flex", alignItems: "center", gap: "6px", fontWeight: 600 }}>
                    <span class={`led ${n.online ? "on" : "off"}`} />
                    <span style={{ overflow: "hidden", textOverflow: "ellipsis", whiteSpace: "nowrap" }}>{n.name}</span>
                  </div>
                  <div class="mono t2" style={{ fontSize: "10.5px", marginTop: "3px", display: "flex", gap: "8px" }}>
                    <span>CPU {n.cpu ?? 0}%</span>
                    <span class="s3">↓ {fmtRate(n.rx_bps)}</span>
                    <span class="s2">↑ {fmtRate(n.tx_bps)}</span>
                  </div>
                </div>
              ))}
            </div>
          ) : null}
          <div class="g-ro">DRAG ROTATE · CLICK BEACON</div>
          <div class="g-lg">
            <span><span class="s3">■</span> RX</span>
            <span><span class="s2">■</span> TX</span>
          </div>
        </div>

        <div class="reg">
          <div class="reg-h">
            <span class="cap">REGIONS</span>
            <span class="mono t3">{regions.length}</span>
          </div>
          <div class="reg-l">
            {regions.length === 0 ? (
              <div class="t3 mono" style={{ padding: "18px 12px", fontSize: "11px" }}>暂无带坐标节点</div>
            ) : (
              regions.map((r) => (
                <button
                  key={r.code}
                  class={`rg${selectedRegion === r.code ? " on" : ""}`}
                  onClick={() => {
                    const next = selectedRegion === r.code ? "ALL" : r.code;
                    onSelectRegion(next);
                    if (next !== "ALL") {
                      setFocusCode(next);
                      aimRegion(next);
                    }
                  }}
                >
                  <span class="rc">{r.code}</span>
                  <span>{r.name}</span>
                  <span class="mono t2">{r.nodes.length}</span>
                  <div class="io">
                    <span class="s3">↓ {fmtRate(r.rx)}</span>
                    <span class="s2">↑ {fmtRate(r.tx)}</span>
                  </div>
                </button>
              ))
            )}
          </div>
        </div>
      </div>
    </section>
  );
}
