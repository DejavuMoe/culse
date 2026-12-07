import { useEffect, useRef } from "preact/hooks";
import { getCanvasPalette, syncCanvasSize, withAlpha } from "../canvas";
import { ringAt, ringMax, type RingBuf } from "../live";
import { reducedMotion } from "./Num";

interface SparkProps {
  /** solid series (download) */
  a: RingBuf;
  /** dashed series (upload) */
  b: RingBuf;
  /** buffer length; one sample is kept off-screen on the left so scrolling has something to reveal */
  cap: number;
  /** changes exactly when a new sample was appended */
  tick: number;
  /** hero/detail trace uses 60fps cap; compact card trace uses 30fps cap to save CPU/GPU */
  hero?: boolean;
}

/** Shared zero-allocation scratch buffers for Fritsch-Carlson monotone cubic Hermite splines. */
const MAX_PTS = 128;
const XS = new Float64Array(MAX_PTS);
const YS = new Float64Array(MAX_PTS);
const DS = new Float64Array(MAX_PTS);
const MS = new Float64Array(MAX_PTS);

interface SparkInst {
  cv: HTMLCanvasElement;
  ctx: CanvasRenderingContext2D;
  a: RingBuf;
  b: RingBuf;
  cap: number;
  tick: number;
  hero: boolean;
  w: number;
  h: number;
  dpr: number;
  visible: boolean;
  cursor: number;
  hasCursor: boolean;
  lastTick: number;
  lastTickMs: number;
  avgIv: number;
  displayPeak: number;
  lastFrameMs: number;
  lastPaintMs: number;
  fillGrad: CanvasGradient | null;
  fadeGrad: CanvasGradient | null;
  gradKey: string;
  dirty: boolean;
}

const allSparks = new Set<SparkInst>();
const activeSparks = new Set<SparkInst>();
const elToSpark = new WeakMap<Element, SparkInst>();
let sharedRaf = 0;
let sharedIo: IntersectionObserver | null = null;
let sharedRo: ResizeObserver | null = null;
let visBound = false;

function ensureObservers(): void {
  if (!sharedIo && typeof IntersectionObserver === "function") {
    sharedIo = new IntersectionObserver((entries) => {
      for (const e of entries) {
        const inst = elToSpark.get(e.target);
        if (!inst) continue;
        inst.visible = e.isIntersecting;
        if (inst.visible) {
          inst.lastFrameMs = 0;
          inst.dirty = true;
          wakeSpark(inst);
        } else {
          activeSparks.delete(inst);
        }
      }
      if (activeSparks.size === 0 && sharedRaf) {
        cancelAnimationFrame(sharedRaf);
        sharedRaf = 0;
      }
    });
  }
  if (!sharedRo && typeof ResizeObserver === "function") {
    sharedRo = new ResizeObserver((entries) => {
      for (const e of entries) {
        const inst = elToSpark.get(e.target);
        if (!inst) continue;
        if (syncCanvasSize(inst.cv, inst)) {
          inst.gradKey = "";
          inst.dirty = true;
          wakeSpark(inst);
        }
      }
    });
  }
  if (!visBound) {
    visBound = true;
    document.addEventListener("visibilitychange", () => {
      if (document.hidden) {
        if (sharedRaf) { cancelAnimationFrame(sharedRaf); sharedRaf = 0; }
      } else {
        for (const inst of allSparks) {
          if (!inst.visible) continue;
          inst.lastFrameMs = 0;
          inst.dirty = true;
          wakeSpark(inst);
        }
      }
    });
  }
}

function traceMonotone(ctx: CanvasRenderingContext2D, n: number, step: number): void {
  if (n < 2) return;
  for (let i = 0; i < n - 1; i++) DS[i] = YS[i + 1] - YS[i];
  MS[0] = DS[0];
  MS[n - 1] = DS[n - 2];
  for (let i = 1; i < n - 1; i++) {
    const d0 = DS[i - 1], d1 = DS[i];
    MS[i] = d0 * d1 <= 0 ? 0 : (2 * d0 * d1) / (d0 + d1);
  }
  const h3 = step / 3;
  ctx.moveTo(XS[0], YS[0]);
  for (let i = 0; i < n - 1; i++) {
    ctx.bezierCurveTo(
      XS[i] + h3, YS[i] + MS[i] / 3,
      XS[i + 1] - h3, YS[i + 1] - MS[i + 1] / 3,
      XS[i + 1], YS[i + 1]
    );
  }
}

function paintSpark(s: SparkInst, now: number): boolean {
  if (!s.visible || document.hidden) return false;
  if (s.w === 0 || s.h === 0) syncCanvasSize(s.cv, s);
  const { w, h, dpr, ctx } = s;
  if (!w || !h) return false;

  // Adaptive frame pacing: hero/detail capped at 60fps, small cards at 30fps (0.07px/frame -> identical smoothness).
  const minInterval = s.hero ? 15 : 31;
  if (!s.dirty && s.lastPaintMs > 0 && now - s.lastPaintMs < minInterval) return true;

  const dtMs = s.lastFrameMs > 0 ? Math.min(100, Math.max(0, now - s.lastFrameMs)) : 0;
  s.lastFrameMs = now;
  s.lastPaintMs = now;
  s.dirty = false;

  const reduced = reducedMotion();
  const lenA = Math.min(s.a.len, MAX_PTS);
  const lenB = Math.min(s.b.len, MAX_PTS);
  const maxLen = Math.max(lenA, lenB);

  const rawPeak = Math.max(ringMax(s.a), ringMax(s.b));
  const targetPeak = Math.max(1, rawPeak) * 1.18;

  if (!s.displayPeak || reduced || dtMs === 0) {
    s.displayPeak = s.displayPeak || targetPeak;
    if (reduced) s.displayPeak = targetPeak;
  } else {
    const k = 1 - Math.exp(-4.5 * (dtMs / 1000));
    s.displayPeak += (targetPeak - s.displayPeak) * k;
    if (Math.abs(targetPeak - s.displayPeak) <= targetPeak * 0.002) {
      s.displayPeak = targetPeak;
    }
  }

  // Phase-locked constant-velocity cursor: keeps a ~1-sample lookahead buffer so jitter never stalls or teleports.
  if (maxLen < 2 || reduced) {
    s.cursor = s.tick;
    s.hasCursor = maxLen >= 2;
  } else if (!s.hasCursor) {
    s.cursor = Math.max(0, s.tick - (maxLen === 2 ? 0.85 : 1));
    s.hasCursor = true;
  } else {
    const lag = s.tick - s.cursor;
    if (lag > 3.2 || lag < 0) {
      s.cursor = Math.max(0, s.tick - 1);
    } else if (lag > 0.0005 && dtMs > 0) {
      const gain = lag >= 1 ? 1 + (lag - 1) * 1.1 : 0.28 + 0.72 * lag;
      s.cursor = Math.min(s.tick, s.cursor + (dtMs / s.avgIv) * gain);
    }
  }

  const pal = getCanvasPalette();
  const gKey = `${w}x${h}:${pal.theme}`;
  if (s.gradKey !== gKey) {
    s.gradKey = gKey;
    const fg = ctx.createLinearGradient(0, 1, 0, h - 1);
    fg.addColorStop(0, withAlpha(pal.rx, 0.16));
    fg.addColorStop(1, withAlpha(pal.rx, 0));
    s.fillGrad = fg;

    const fadeStop = Math.min(0.28, 28 / Math.max(1, w));
    const mg = ctx.createLinearGradient(0, 0, w, 0);
    mg.addColorStop(0, withAlpha(pal.ink, 0));
    mg.addColorStop(fadeStop, withAlpha(pal.ink, 1));
    mg.addColorStop(1, withAlpha(pal.ink, 1));
    s.fadeGrad = mg;
  }

  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w, h);

  const baseY = Math.floor(h - 1) + 0.5;
  const plotTop = 1.5;
  const plotH = Math.max(1, baseY - plotTop);
  const slots = Math.max(1, s.cap - 2);
  const pxStep = w / slots;
  const invPeak = plotH / s.displayPeak;

  // Baseline (crisp 1px dashed)
  ctx.beginPath();
  ctx.setLineDash([2, 4]);
  ctx.strokeStyle = pal.line2;
  ctx.lineWidth = 1;
  ctx.moveTo(0, baseY);
  ctx.lineTo(w, baseY);
  ctx.stroke();
  ctx.setLineDash([]);

  // Series A (download): gradient area fill + crisp solid monotone curve
  if (lenA >= 2) {
    for (let i = 0; i < lenA; i++) {
      const m = s.tick - (lenA - 1 - i);
      XS[i] = w - (s.cursor - m) * pxStep;
      YS[i] = baseY - ringAt(s.a, i) * invPeak;
    }
    if (s.fillGrad) {
      ctx.beginPath();
      traceMonotone(ctx, lenA, pxStep);
      ctx.lineTo(XS[lenA - 1], baseY);
      ctx.lineTo(XS[0], baseY);
      ctx.closePath();
      ctx.fillStyle = s.fillGrad;
      ctx.fill();
    }
    ctx.beginPath();
    traceMonotone(ctx, lenA, pxStep);
    ctx.strokeStyle = pal.rx;
    ctx.lineWidth = 1.5;
    ctx.lineJoin = "round";
    ctx.lineCap = "round";
    ctx.stroke();
  }

  // Series B (upload): crisp dashed monotone curve
  if (lenB >= 2) {
    for (let i = 0; i < lenB; i++) {
      const m = s.tick - (lenB - 1 - i);
      XS[i] = w - (s.cursor - m) * pxStep;
      YS[i] = baseY - ringAt(s.b, i) * invPeak;
    }
    ctx.beginPath();
    traceMonotone(ctx, lenB, pxStep);
    ctx.strokeStyle = pal.tx;
    ctx.lineWidth = 1.25;
    ctx.lineJoin = "round";
    ctx.lineCap = "round";
    ctx.setLineDash([3, 3]);
    ctx.stroke();
    ctx.setLineDash([]);
  }

  // Built-in left-edge alpha fade in one full-width composite pass (no CSS mask-image compositor layer)
  if (s.fadeGrad && maxLen >= 2) {
    ctx.save();
    ctx.globalCompositeOperation = "destination-in";
    ctx.fillStyle = s.fadeGrad;
    ctx.fillRect(0, 0, w, h);
    ctx.restore();
  }

  if (reduced || maxLen < 2) return false;
  const peakSettled = Math.abs(targetPeak - s.displayPeak) <= targetPeak * 0.002;
  // Quiet all-zero trace needs zero continuous animation frames once settled.
  if (rawPeak === 0 && peakSettled) return false;
  return (s.tick - s.cursor) > 0.0005 || !peakSettled;
}

function tickAll(now: number): void {
  sharedRaf = 0;
  if (document.hidden) return;
  for (const inst of activeSparks) {
    const keep = paintSpark(inst, now);
    if (!keep) {
      inst.lastFrameMs = 0;
      activeSparks.delete(inst);
    }
  }
  if (activeSparks.size > 0) {
    sharedRaf = requestAnimationFrame(tickAll);
  }
}

function wakeSpark(inst: SparkInst): void {
  if (!inst.visible || document.hidden) return;
  activeSparks.add(inst);
  if (!sharedRaf) sharedRaf = requestAnimationFrame(tickAll);
}

/** Forces every mounted visible spark to repaint (e.g. immediately on theme change). */
export function repaintAllSparks(): void {
  for (const inst of allSparks) {
    inst.gradKey = "";
    inst.dirty = true;
    wakeSpark(inst);
  }
}

/**
 * DPR-native Canvas2D live traffic trace.
 *
 * Renders monotone cubic Hermite splines directly in device pixels with phase-locked continuous
 * scrolling and exponential Y-axis easing, driven by a single shared rAF loop + IntersectionObserver.
 * Eliminates SVG scaleY GPU-bitmap blurring, jittery stall/teleport animation, and off-screen work.
 */
export function Spark({ a, b, cap, tick, hero = false }: SparkProps) {
  const cvRef = useRef<HTMLCanvasElement | null>(null);
  const instRef = useRef<SparkInst | null>(null);

  useEffect(() => {
    const cv = cvRef.current;
    if (!cv) return;
    const ctx = cv.getContext("2d");
    if (!ctx) return;

    ensureObservers();
    const inst: SparkInst = {
      cv, ctx, a, b, cap, tick, hero,
      w: 0, h: 0, dpr: 1,
      visible: true,
      cursor: tick,
      hasCursor: false,
      lastTick: tick,
      lastTickMs: 0,
      avgIv: 2000,
      displayPeak: 0,
      lastFrameMs: 0,
      lastPaintMs: 0,
      fillGrad: null,
      fadeGrad: null,
      gradKey: "",
      dirty: true
    };
    instRef.current = inst;
    allSparks.add(inst);
    elToSpark.set(cv, inst);
    syncCanvasSize(cv, inst);
    sharedIo?.observe(cv);
    sharedRo?.observe(cv);
    wakeSpark(inst);

    return () => {
      sharedIo?.unobserve(cv);
      sharedRo?.unobserve(cv);
      allSparks.delete(inst);
      activeSparks.delete(inst);
      instRef.current = null;
      if (activeSparks.size === 0 && sharedRaf) {
        cancelAnimationFrame(sharedRaf);
        sharedRaf = 0;
      }
    };
  }, []);

  const inst = instRef.current;
  if (inst) {
    inst.a = a;
    inst.b = b;
    inst.cap = cap;
    inst.hero = hero;
    if (tick !== inst.lastTick) {
      const now = performance.now();
      if (inst.lastTickMs > 0) {
        const dt = now - inst.lastTickMs;
        if (dt >= 400 && dt <= 6000) {
          inst.avgIv = inst.avgIv * 0.78 + dt * 0.22;
        }
      }
      if (tick < inst.lastTick) {
        inst.hasCursor = false;
        inst.cursor = tick;
      }
      inst.lastTick = tick;
      inst.lastTickMs = now;
      inst.tick = tick;
      inst.dirty = true;
      wakeSpark(inst);
    }
  }

  return <canvas ref={cvRef} class="spark" aria-hidden="true" />;
}
