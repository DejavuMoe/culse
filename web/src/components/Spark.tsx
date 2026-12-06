import { useLayoutEffect, useMemo, useRef, useState } from "preact/hooks";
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
}

const W = 1000;
const H = 100;
const RENORM_RATIO = 32;
let uid = 0;

function buildPath(vals: RingBuf, step: number, ref: number): string {
  const n = vals.len;
  if (n < 2) return "";
  let d = "";
  for (let i = 0; i < n; i++) {
    const x = W - (n - 1 - i) * step;
    const y = H - (ringAt(vals, i) / ref) * H;
    d += `${i ? "L" : "M"}${x.toFixed(1)} ${y.toFixed(2)}`;
  }
  return d;
}

/**
 * Live trace that scrolls instead of redrawing.
 *
 * Each new sample is drawn one step past the right edge and the whole trace then slides left
 * over the measured tick interval, so motion is continuous between samples. The vertical scale
 * is a CSS transform that eases when the peak changes, re-normalising the underlying path only
 * across large order-of-magnitude shifts so scaleY never underflows or loses precision.
 */
export function Spark({ a, b, cap, tick }: SparkProps) {
  const [gid] = useState(() => `sg${++uid}`);
  const slide = useRef<SVGGElement | null>(null);
  const anim = useRef<Animation | null>(null);
  const last = useRef({ tick, at: 0 });
  const norm = useRef(0);

  const step = W / Math.max(1, cap - 2);

  const { pa, pb, fill, scaleY } = useMemo(() => {
    const peak = Math.max(1, ringMax(a), ringMax(b));
    let ref = norm.current;
    if (!ref || (peak > 1 && (peak > ref * RENORM_RATIO || (ref > 1 && peak < ref / RENORM_RATIO)))) {
      ref = peak;
      norm.current = ref;
    }
    const denom = ref || 1;
    const pA = buildPath(a, step, denom);
    const pB = buildPath(b, step, denom);
    const fl = pA ? `${pA}L${W} ${H}L${(W - (a.len - 1) * step).toFixed(1)} ${H}Z` : "";
    const sy = Math.max(1e-4, Math.min(1e4, denom / (peak * 1.18)));
    return { pa: pA, pb: pB, fill: fl, scaleY: sy.toPrecision(6) };
  }, [a, b, step, tick]);

  useLayoutEffect(() => {
    const g = slide.current;
    const now = performance.now();
    const prev = last.current;
    if (g && tick !== prev.tick && prev.at > 0 && !reducedMotion() && !document.hidden && typeof g.animate === "function") {
      const dur = Math.max(300, Math.min(4000, now - prev.at));
      anim.current?.cancel();
      anim.current = g.animate([{ transform: `translateX(${step}px)` }, { transform: "translateX(0)" }], { duration: dur, easing: "linear" });
    }
    last.current = { tick, at: now };
  }, [tick, step]);

  return (
    <svg class="spark" viewBox={`0 0 ${W} ${H}`} preserveAspectRatio="none" aria-hidden="true">
      <line x1="0" y1={H} x2={W} y2={H} stroke="var(--line-2)" stroke-width="1" vector-effect="non-scaling-stroke" stroke-dasharray="2 4" />
      {fill ? (
        <defs>
          <linearGradient id={gid} x1="0" y1="0" x2="0" y2="1">
            <stop offset="0" stop-color="var(--rx)" stop-opacity="0.16" />
            <stop offset="1" stop-color="var(--rx)" stop-opacity="0" />
          </linearGradient>
        </defs>
      ) : null}
      <g class="spark-y" style={{ transform: `scaleY(${scaleY})` }}>
        <g ref={slide}>
          {fill ? <path d={fill} fill={`url(#${gid})`} /> : null}
          {pb ? <path d={pb} fill="none" stroke="var(--tx)" stroke-width="1.25" stroke-dasharray="3 3" vector-effect="non-scaling-stroke" stroke-linejoin="round" /> : null}
          {pa ? <path d={pa} fill="none" stroke="var(--rx)" stroke-width="1.5" vector-effect="non-scaling-stroke" stroke-linejoin="round" /> : null}
        </g>
      </g>
    </svg>
  );
}
