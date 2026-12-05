import { useEffect, useRef } from "preact/hooks";
import { rateDigits, rateUnit, rateUnitLabel } from "../format";

const TWEEN_MS = 650;

export const reducedMotion = (): boolean =>
  typeof matchMedia === "function" && matchMedia("(prefers-reduced-motion: reduce)").matches;

/**
 * A number that eases to each new value instead of snapping.
 * Frames write straight into the text node, so a tick never re-renders the parent tree.
 */
export function Num({ value, format, class: cls }: { value: number; format: (v: number) => string; class?: string }) {
  const el = useRef<HTMLSpanElement | null>(null);
  const cur = useRef(value);
  const fmt = useRef(format);
  fmt.current = format;

  useEffect(() => {
    const text = el.current?.firstChild as Text | null;
    if (!text) return;
    const from = cur.current;
    if (from === value || reducedMotion() || document.hidden) {
      cur.current = value;
      text.data = fmt.current(value);
      return;
    }
    const t0 = performance.now();
    let raf = 0;
    const step = (t: number) => {
      const k = Math.min(1, (t - t0) / TWEEN_MS);
      const eased = 1 - (1 - k) ** 3;
      cur.current = from + (value - from) * eased;
      text.data = fmt.current(cur.current);
      if (k < 1) raf = requestAnimationFrame(step);
    };
    raf = requestAnimationFrame(step);
    return () => cancelAnimationFrame(raf);
  }, [value]);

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
export function Rate({ bps = 0, class: cls }: { bps?: number; class?: string }) {
  const unit = useRef<number | undefined>(undefined);
  const next = rateUnit(bps, unit.current);
  unit.current = next;
  return (
    <span class={cls ? `rate ${cls}` : "rate"}>
      <Num value={bps} format={(v) => rateDigits(v, next)} class="rate-n" />
      <span class="rate-u">{rateUnitLabel(next)}</span>
    </span>
  );
}
