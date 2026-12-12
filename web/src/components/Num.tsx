import { useEffect, useRef } from "preact/hooks";
import { bytesParts, rateDigits, rateUnit, rateUnitLabel } from "../format";

const TWEEN_MS = 650;

let reduceMq: MediaQueryList | null = null;
let reduceCached = false;

export function reducedMotion(): boolean {
  if (typeof matchMedia !== "function") return false;
  if (!reduceMq) {
    reduceMq = matchMedia("(prefers-reduced-motion: reduce)");
    reduceCached = reduceMq.matches;
    reduceMq.addEventListener("change", () => { reduceCached = !!reduceMq?.matches; });
  }
  return reduceCached;
}

interface TweenJob {
  from: number;
  to: number;
  t0: number;
  step: (v: number) => void;
}

/** One shared rAF loop drives every active number tween on the page instead of 100+ per-component loops. */
const activeTweens = new Set<TweenJob>();
let sharedRaf = 0;
let visBound = false;

function stopTweensOnHide(): void {
  if (!document.hidden || activeTweens.size === 0) return;
  for (const job of activeTweens) job.step(job.to);
  activeTweens.clear();
  if (sharedRaf) {
    cancelAnimationFrame(sharedRaf);
    sharedRaf = 0;
  }
}

function tickTweens(now: number): void {
  sharedRaf = 0;
  if (document.hidden) { stopTweensOnHide(); return; }
  for (const job of activeTweens) {
    const k = Math.min(1, (now - job.t0) / TWEEN_MS);
    const eased = 1 - (1 - k) ** 3;
    job.step(job.from + (job.to - job.from) * eased);
    if (k >= 1) activeTweens.delete(job);
  }
  if (activeTweens.size > 0) sharedRaf = requestAnimationFrame(tickTweens);
}

function scheduleTween(job: TweenJob): void {
  if (!visBound) {
    visBound = true;
    document.addEventListener("visibilitychange", stopTweensOnHide);
  }
  activeTweens.add(job);
  if (!sharedRaf) sharedRaf = requestAnimationFrame(tickTweens);
}

function cancelTween(job: TweenJob | null): void {
  if (!job) return;
  activeTweens.delete(job);
  if (activeTweens.size === 0 && sharedRaf) {
    cancelAnimationFrame(sharedRaf);
    sharedRaf = 0;
  }
}

/**
 * A number that eases to each new value instead of snapping.
 * Writes straight into the text node only when the formatted string actually changes.
 */
function Num({ value, format, unitKey, class: cls }: {
  value: number;
  format: (v: number) => string;
  unitKey?: number;
  class?: string;
}) {
  const el = useRef<HTMLSpanElement | null>(null);
  const cur = useRef(value);
  const fmt = useRef(format);
  const job = useRef<TweenJob | null>(null);
  fmt.current = format;

  useEffect(() => {
    cancelTween(job.current);
    job.current = null;
    const text = el.current?.firstChild as Text | null;
    if (!text) return;
    const from = cur.current;
    if (from === value || reducedMotion() || document.hidden) {
      cur.current = value;
      const next = fmt.current(value);
      if (text.data !== next) text.data = next;
      return;
    }
    const nextJob: TweenJob = {
      from,
      to: value,
      t0: performance.now(),
      step: (v) => {
        cur.current = v;
        const next = fmt.current(v);
        if (text.data !== next) text.data = next;
      }
    };
    job.current = nextJob;
    scheduleTween(nextJob);
    return () => {
      cancelTween(nextJob);
      if (job.current === nextJob) job.current = null;
    };
  }, [value, unitKey]);

  return <span ref={el} class={cls}>{format(cur.current)}</span>;
}

const pct = (v: number) => `${Math.round(v)}%`;
const RATE_FMTS: Array<(v: number) => string> = [
  (v) => rateDigits(v, 0),
  (v) => rateDigits(v, 1),
  (v) => rateDigits(v, 2),
  (v) => rateDigits(v, 3)
];

export function Pct({ value, class: cls }: { value: number; class?: string }) {
  return <Num value={value} format={pct} class={cls} />;
}

/**
 * Live transfer rate. The unit is chosen from the target value with hysteresis and the digits
 * sit in a fixed-width, right-aligned box, so neither the unit nor its neighbours jump around.
 */
export function Rate({ bps = 0 }: { bps?: number }) {
  const unit = useRef<number | undefined>(undefined);
  const next = rateUnit(bps, unit.current);
  unit.current = next;
  return (
    <span class="rate">
      <Num value={bps} unitKey={next} format={RATE_FMTS[next]} class="rate-n" />
      <span class="rate-u">{rateUnitLabel(next)}</span>
    </span>
  );
}

/** A rate nobody knows (the node is offline): a dash in the digits' box, the unit's box kept empty. */
export function RateNone() {
  return (
    <span class="rate">
      <span class="rate-n">—</span>
      <span class="rate-u" />
    </span>
  );
}

/** A byte count to three figures, digits and unit each in a fixed box so a new value never moves its neighbours. */
export function Bytes({ bytes = 0 }: { bytes?: number }) {
  const [n, u] = bytesParts(bytes);
  return (
    <span class="bytes">
      <span class="bytes-n">{n}</span>
      <span class="bytes-u">{u}</span>
    </span>
  );
}
