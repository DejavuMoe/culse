import type { JSX } from "preact";

interface MeterProps {
  pct: number;
  warnAt?: number;
  errAt?: number;
  /** optional threshold tick, in percent */
  marker?: number;
  /** accessible label for assistive technology */
  label?: string;
}

/** 3px usage hairline: ink until warnAt, then warn, then err. */
export function Meter({ pct, warnAt = 75, errAt = 90, marker, label }: MeterProps): JSX.Element {
  const v = Math.max(0, Math.min(100, Number.isFinite(pct) ? pct : 0));
  const cls = v >= errAt ? "bar e" : v >= warnAt ? "bar w" : "bar";
  return (
    <div class={cls} role="meter" aria-label={label} aria-valuemin={0} aria-valuemax={100} aria-valuenow={Math.round(v)}>
      <i style={{ transform: `scaleX(${(v / 100).toFixed(4)})` }} />
      {marker !== undefined && marker > 0 && marker < 100 ? <s style={{ left: `${marker}%` }} /> : null}
    </div>
  );
}
