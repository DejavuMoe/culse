import type { JSX } from "preact";

interface SegMeterProps {
  pct: number;
  variant?: "default" | "zram" | "secondary";
  warnAt?: number;
  errAt?: number;
  marker?: number;
  small?: boolean;
}

export function SegMeter({
  pct,
  variant = "default",
  warnAt = 70,
  errAt = 88,
  marker,
  small = false
}: SegMeterProps): JSX.Element {
  const clamped = Math.max(0, Math.min(100, Number.isFinite(pct) ? pct : 0));
  let cls = "seg";
  if (small) cls += " sm";
  if (variant === "zram") cls += " z";
  else if (variant === "secondary") cls += " u2";
  else if (clamped >= errAt) cls += " e";
  else if (clamped >= warnAt) cls += " w";

  return (
    <div class={cls} style={{ "--q": (clamped / 100).toFixed(3) } as JSX.CSSProperties}>
      <i />
      {marker !== undefined && marker > 0 && marker < 100 ? (
        <s style={{ "--m": (marker / 100).toFixed(3) } as JSX.CSSProperties} />
      ) : null}
    </div>
  );
}
