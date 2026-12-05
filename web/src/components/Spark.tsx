import { useLayoutEffect, useRef, useState } from "preact/hooks";
import { reducedMotion } from "./Num";

interface SparkProps {
  /** solid series (download) */
  a: number[];
  /** dashed series (upload) */
  b?: number[];
  /** buffer length; one sample is kept off-screen on the left so scrolling has something to reveal */
  cap: number;
  /** soft fill under series a */
  area?: boolean;
  /** changes exactly when a new sample was appended */
  tick: number;
}

const W = 1000;
const H = 100;
let uid = 0;

/**
 * Live trace that scrolls instead of redrawing.
 *
 * Each new sample is drawn one step past the right edge and the whole trace then slides left
 * over the measured tick interval, so motion is continuous between samples. The vertical scale
 * is a CSS transform that eases when the peak changes, rather than a recomputed path that jumps.
 */
export function Spark({ a, b = [], cap, area = false, tick }: SparkProps) {
  const [gid] = useState(() => `sg${++uid}`);
  const slide = useRef<SVGGElement | null>(null);
  const last = useRef({ tick, at: 0 });
  // Paths are written against a fixed reference so only the transform has to change with the peak.
  const norm = useRef(0);

  const peak = Math.max(1, ...a, ...b);
  if (!norm.current && peak > 1) norm.current = peak;
  const ref = norm.current || 1;
  const step = W / Math.max(1, cap - 2);

  const path = (vals: number[]): string => {
    const n = vals.length;
    if (n < 2) return "";
    let d = "";
    for (let i = 0; i < n; i++) {
      const x = W - (n - 1 - i) * step;
      const y = H - (vals[i] / ref) * H;
      d += `${i ? "L" : "M"}${x.toFixed(1)} ${y.toFixed(2)}`;
    }
    return d;
  };

  const pa = path(a);
  const pb = path(b);
  const fill = area && pa ? `${pa}L${W} ${H}L${(W - (a.length - 1) * step).toFixed(1)} ${H}Z` : "";

  useLayoutEffect(() => {
    const g = slide.current;
    const now = performance.now();
    const prev = last.current;
    if (g && tick !== prev.tick && prev.at > 0 && !reducedMotion() && !document.hidden && typeof g.animate === "function") {
      const dur = Math.max(300, Math.min(4000, now - prev.at));
      g.animate([{ transform: `translateX(${step}px)` }, { transform: "translateX(0)" }], { duration: dur, easing: "linear" });
    }
    last.current = { tick, at: now };
  }, [tick]);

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
      <g class="spark-y" style={{ transform: `scaleY(${(ref / (peak * 1.18)).toFixed(5)})` }}>
        <g ref={slide}>
          {fill ? <path d={fill} fill={`url(#${gid})`} /> : null}
          {pb ? <path d={pb} fill="none" stroke="var(--tx)" stroke-width="1.25" stroke-dasharray="3 3" vector-effect="non-scaling-stroke" stroke-linejoin="round" /> : null}
          {pa ? <path d={pa} fill="none" stroke="var(--rx)" stroke-width="1.5" vector-effect="non-scaling-stroke" stroke-linejoin="round" /> : null}
        </g>
      </g>
    </svg>
  );
}
