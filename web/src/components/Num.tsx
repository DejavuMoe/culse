import { useEffect, useRef } from "preact/hooks";
import { rateDigits, rateUnit, rateUnitLabel } from "../format";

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

function tickTweens(now: number): void {
  sharedRaf = 0;
  for (const job of activeTweens) {
    const k = Math.min(1, (now - job.t0) / TWEEN_MS);
    const eased = 1 - (1 - k) ** 3;
    job.step(job.from + (job.to - job.from) * eased);
    if (k >= 1) activeTweens.delete(job);
  }
  if (activeTweens.size > 0) sharedRaf = requestAnimationFrame(tickTweens);
}

function scheduleTween(job: TweenJob): void {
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
 * Frames write straight into the text node, so a tick never re-renders the parent tree.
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
      text.data = fmt.current(value);
      return;
    }
    const nextJob: TweenJob = {
      from,
      to: value,
      t0: performance.now(),
      step: (v) => {
        cur.current = v;
        text.data = fmt.current(v);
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
      <Num value={bps} unitKey={next} format={(v) => rateDigits(v, next)} class="rate-n" />
      <span class="rate-u">{rateUnitLabel(next)}</span>
    </span>
  );
}
