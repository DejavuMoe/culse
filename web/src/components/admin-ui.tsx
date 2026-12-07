import type { ComponentChildren, RefObject } from "preact";
import { useEffect, useLayoutEffect, useRef, useState } from "preact/hooks";
import { Icon } from "./Icon";
import { opensUp, useDismiss, type Action } from "./ui";

/* -------------------------------------------------------------------- date */

const p2 = (n: number) => String(n).padStart(2, "0");
const isoOf = (y: number, m: number, d: number) => `${y}-${p2(m + 1)}-${p2(d)}`;

function parseIso(s: string): { y: number; m: number; d: number } | null {
  const hit = /^(\d{4})-(\d{1,2})-(\d{1,2})$/.exec(s.trim().replace(/[/.]/g, "-"));
  if (!hit) return null;
  const y = Number(hit[1]), m = Number(hit[2]) - 1, d = Number(hit[3]);
  const dt = new Date(y, m, d);
  return dt.getFullYear() === y && dt.getMonth() === m && dt.getDate() === d ? { y, m, d } : null;
}

const WEEK = ["一", "二", "三", "四", "五", "六", "日"];

type DateDraft =
  | { kind: "clean" }
  | { kind: "editing"; text: string }
  | { kind: "invalid"; text: string };

type CalPopover =
  | { kind: "closed" }
  | { kind: "open"; placement: "down" | "up"; year: number; month: number };

/** A date typed as YYYY-MM-DD or picked from a small calendar. Empty means "no date". */
export function DateField({ value, onChange, onValidityChange, label, placeholder }: {
  value: string;
  onChange: (v: string) => void;
  onValidityChange?: (valid: boolean) => void;
  label: string;
  placeholder?: string;
}) {
  const root = useRef<HTMLDivElement>(null);
  const trigger = useRef<HTMLButtonElement>(null);
  const [draft, setDraft] = useState<DateDraft>({ kind: "clean" });
  const [pop, setPop] = useState<CalPopover>({ kind: "closed" });

  useEffect(() => {
    setDraft({ kind: "clean" });
    onValidityChange?.(true);
  }, [value]);

  const closeCal = () => setPop({ kind: "closed" });
  useDismiss(root, pop.kind === "open", () => {
    closeCal();
    trigger.current?.focus();
  });

  const shownText = draft.kind === "clean" ? value : draft.text;
  const bad = draft.kind === "invalid";

  const commit = (raw: string) => {
    if (raw.trim() === "") {
      setDraft({ kind: "clean" });
      onValidityChange?.(true);
      if (value) onChange("");
      return;
    }
    const p = parseIso(raw);
    if (!p) {
      setDraft({ kind: "invalid", text: raw });
      onValidityChange?.(false);
      return;
    }
    const next = isoOf(p.y, p.m, p.d);
    setDraft({ kind: "clean" });
    onValidityChange?.(true);
    if (next !== value) onChange(next);
  };

  const toggle = () => {
    if (pop.kind === "open") { closeCal(); return; }
    const today = new Date();
    const p = parseIso(shownText) ?? parseIso(value);
    setPop({
      kind: "open",
      placement: opensUp(root.current, 300) ? "up" : "down",
      year: p?.y ?? today.getFullYear(),
      month: p?.m ?? today.getMonth()
    });
  };

  const shift = (months: number) => setPop((cur) => {
    if (cur.kind !== "open") return cur;
    const d = new Date(cur.year, cur.month + months, 1);
    return { ...cur, year: d.getFullYear(), month: d.getMonth() };
  });

  const choose = (v: string) => {
    closeCal();
    setDraft({ kind: "clean" });
    onValidityChange?.(true);
    if (v !== value) onChange(v);
  };

  const open = pop.kind === "open";
  let cells: number[] | null = null;
  let todayY = 0, todayM = 0, todayD = 0;
  let sel: { y: number; m: number; d: number } | null = null;
  if (pop.kind === "open") {
    const today = new Date();
    todayY = today.getFullYear();
    todayM = today.getMonth();
    todayD = today.getDate();
    sel = parseIso(value);
    // Always six weeks, so the popover keeps its height from month to month.
    const lead = (new Date(pop.year, pop.month, 1).getDay() + 6) % 7;
    const days = new Date(pop.year, pop.month + 1, 0).getDate();
    cells = Array.from({ length: 42 }, (_, i) => (i >= lead && i < lead + days ? i - lead + 1 : 0));
  }

  return (
    <div ref={root} class={`date${open ? " open" : ""}`}>
      <input
        class="input mono"
        inputMode="numeric"
        aria-label={label}
        aria-invalid={bad}
        placeholder={placeholder}
        value={shownText}
        onInput={(e) => {
          const v = e.currentTarget.value;
          setDraft({ kind: "editing", text: v });
          const ok = v.trim() === "" || parseIso(v) !== null;
          onValidityChange?.(ok);
        }}
        onBlur={(e) => commit(e.currentTarget.value)}
        onKeyDown={(e) => { if (e.key === "Enter") { e.preventDefault(); commit(e.currentTarget.value); } }}
      />
      <button ref={trigger} type="button" class="date-b" aria-label="打开日历" aria-expanded={open} onClick={toggle}>
        <Icon name="cal" size={14} />
      </button>
      {pop.kind === "open" && cells ? (
        <div class={`cal${pop.placement === "up" ? " up" : ""}`} role="group" aria-label={label}>
          <div class="cal-h">
            <button type="button" aria-label="上一年" onClick={() => shift(-12)}><Icon name="prev2" size={14} /></button>
            <button type="button" aria-label="上个月" onClick={() => shift(-1)}><Icon name="prev" size={14} /></button>
            <span class="cal-t">{pop.year} 年 {pop.month + 1} 月</span>
            <button type="button" aria-label="下个月" onClick={() => shift(1)}><Icon name="next" size={14} /></button>
            <button type="button" aria-label="下一年" onClick={() => shift(12)}><Icon name="next2" size={14} /></button>
          </div>
          <div class="cal-g">
            {WEEK.map((w) => <span key={w} class="cal-w">{w}</span>)}
            {cells.map((d, i) => d === 0 ? <span key={i} /> : (() => {
              const isSel = !!sel && sel.y === pop.year && sel.m === pop.month && sel.d === d;
              const isToday = pop.year === todayY && pop.month === todayM && d === todayD;
              return (
                <button
                  key={i}
                  type="button"
                  class={`${isSel ? "on" : ""}${isToday ? " now" : ""}`}
                  aria-pressed={isSel}
                  onClick={() => choose(isoOf(pop.year, pop.month, d))}
                >{d}</button>
              );
            })())}
          </div>
          <div class="cal-f">
            <button type="button" onClick={() => choose("")}>清除</button>
            <button type="button" onClick={() => choose(isoOf(todayY, todayM, todayD))}>今天</button>
          </div>
        </div>
      ) : null}
    </div>
  );
}

/* ------------------------------------------------------------------ switch */

export function Switch({ checked, onChange, label }: { checked: boolean; onChange: (v: boolean) => void; label: string }) {
  return (
    <button type="button" class="sw" role="switch" aria-checked={checked} aria-label={label} onClick={() => onChange(!checked)}>
      <i />
    </button>
  );
}

/** The error of a failed action, in the row where it was triggered. Takes no space while idle. */
export function ActionNote({ action }: { action: Action }) {
  return action.phase === "failed"
    ? <span class="note err" role="alert">{action.message}</span>
    : <span class="note" aria-hidden="true" />;
}

/* --------------------------------------------------- armed (two-press) button */

const ARMED_MS = 4000;
const GUARD_MS = 350;

type ArmedState =
  | { kind: "idle" }
  | { kind: "armed"; armedAt: number }
  | { kind: "busy" };

/**
 * Destructive action without a dialog: the first press arms the button (solid red, a bar drains for
 * four seconds), the second press runs it. It stands down on timeout, Escape or blur, and ignores a
 * second press that comes within 350 ms of the first, so a double-click cannot delete anything.
 */
export function ArmedButton({ label, confirm, hint, disabled, onConfirm, class: cls = "btn" }: {
  label: string;
  confirm: string;
  /** shown beside the button while armed: names what will be removed */
  hint?: string;
  disabled?: boolean;
  onConfirm: () => Promise<unknown>;
  class?: string;
}) {
  const [st, setSt] = useState<ArmedState>({ kind: "idle" });
  const timer = useRef(0);
  const alive = useRef(true);
  const btn = useRef<HTMLButtonElement>(null);

  useEffect(() => {
    alive.current = true;
    return () => { alive.current = false; clearTimeout(timer.current); };
  }, []);

  const standDown = () => {
    clearTimeout(timer.current);
    if (alive.current) setSt((cur) => (cur.kind === "armed" ? { kind: "idle" } : cur));
  };

  // Safari does not focus a button on click, so blur and the button's own keydown are not enough:
  // while armed, Escape anywhere and a press anywhere else also stand it down.
  const isArmed = st.kind === "armed";
  const isBusy = st.kind === "busy";

  useEffect(() => {
    if (!isArmed) return;
    const key = (e: KeyboardEvent) => { if (e.key === "Escape") standDown(); };
    const down = (e: PointerEvent) => { if (btn.current && !btn.current.contains(e.target as Node)) standDown(); };
    document.addEventListener("keydown", key);
    document.addEventListener("pointerdown", down, true);
    return () => {
      document.removeEventListener("keydown", key);
      document.removeEventListener("pointerdown", down, true);
    };
  }, [isArmed]);

  const press = async () => {
    if (disabled || st.kind === "busy") return;
    if (st.kind === "idle") {
      setSt({ kind: "armed", armedAt: performance.now() });
      timer.current = window.setTimeout(standDown, ARMED_MS);
      return;
    }
    if (performance.now() - st.armedAt < GUARD_MS) return;
    clearTimeout(timer.current);
    setSt({ kind: "busy" });
    try { await onConfirm(); } catch { /* the caller reports failures in place */ }
    if (alive.current) setSt({ kind: "idle" });
  };

  const engaged = st.kind !== "idle";

  return (
    <span class="arm-w">
      <button
        ref={btn}
        type="button"
        class={`${cls} danger arm swap${engaged ? " armed is-done" : ""}`}
        aria-busy={isBusy}
        disabled={disabled || isBusy}
        onClick={press}
        onBlur={() => { if (isArmed) standDown(); }}
      >
        <span class="swap-a" aria-hidden={engaged}>{label}</span>
        <span class="swap-b" aria-hidden={!engaged}>{confirm}</span>
        {isArmed ? <i class="arm-bar" aria-hidden="true" /> : null}
      </button>
      {hint ? <span class={`arm-h${engaged ? " on" : ""}`} aria-live="polite">{engaged ? hint : ""}</span> : null}
    </span>
  );
}

/* -------------------------------------------------------------------- copy */

async function copyText(text: string): Promise<boolean> {
  try {
    await navigator.clipboard.writeText(text);
    return true;
  } catch {
    return false;
  }
}

type CopyState = "idle" | "copied" | "selected";

/** Icon button: the sheets fade out and a check draws itself in. If the clipboard is refused, the text gets selected instead. */
export function CopyIcon({ text, label }: { text: string; label: string }) {
  const [state, setState] = useState<CopyState>("idle");
  const timer = useRef(0);
  const alive = useRef(true);
  useEffect(() => {
    alive.current = true;
    return () => { alive.current = false; clearTimeout(timer.current); };
  }, []);
  const press = async (e: MouseEvent) => {
    e.stopPropagation();
    const btn = e.currentTarget as HTMLElement;
    const ok = await copyText(text);
    if (!alive.current) return;
    if (ok) {
      setState("copied");
      clearTimeout(timer.current);
      timer.current = window.setTimeout(() => { if (alive.current) setState("idle"); }, 1400);
    } else if (btn.previousElementSibling) {
      getSelection()?.selectAllChildren(btn.previousElementSibling);
    }
  };
  const ok = state === "copied";
  return (
    <button type="button" class={`cp${ok ? " ok" : ""}`} aria-label={ok ? "已复制" : `复制 ${label}`} onClick={press}>
      <svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">
        <g class="cp-a">
          <rect x="8.5" y="8.5" width="11" height="11" rx="2" />
          <path d="M15.5 8.5V6.5a2 2 0 0 0-2-2h-7a2 2 0 0 0-2 2v7a2 2 0 0 0 2 2h2" />
        </g>
        <path class="cp-b" d="m5.5 12.5 4.5 4.5 8.5-9.5" pathLength={1} />
      </svg>
    </button>
  );
}

/** Text button for a block of text; `target` is selected when the clipboard is refused. */
export function CopyButton({ text, target, onCopy }: { text: string; target: RefObject<HTMLElement | null>; onCopy?: () => void }) {
  const [state, setState] = useState<CopyState>("idle");
  const timer = useRef(0);
  const alive = useRef(true);
  useEffect(() => {
    alive.current = true;
    return () => { alive.current = false; clearTimeout(timer.current); };
  }, []);
  const press = async () => {
    const ok = await copyText(text);
    if (!alive.current) return;
    if (!ok && target.current) getSelection()?.selectAllChildren(target.current);
    onCopy?.();
    setState(ok ? "copied" : "selected");
    clearTimeout(timer.current);
    timer.current = window.setTimeout(() => { if (alive.current) setState("idle"); }, 2400);
  };
  const active = state !== "idle";
  const statusText = state === "selected" ? "已选中，请手动复制" : state === "copied" ? "已复制" : "";
  // Every label is icon + short text, so the button is as wide as "复制" needs, not as the fallback.
  return (
    <button type="button" class={`btn swap${active ? " is-done" : ""}`} onClick={press}>
      <span class="swap-a" aria-hidden={active}><Icon name="copy" size={14} />复制</span>
      <span class="swap-b" aria-hidden={!active}><Icon name="check" size={14} />{state === "selected" ? "已选中" : "已复制"}</span>
      <span class="sr" role="status">{statusText}</span>
    </button>
  );
}

/* -------------------------------------------------------------- disclosure */

export function Fold({ title, onToggle, children }: { title: string; onToggle?: (open: boolean) => void; children: ComponentChildren }) {
  const [open, setOpen] = useState(false);
  const body = useRef<HTMLDivElement>(null);
  useLayoutEffect(() => { if (body.current) body.current.inert = !open; }, [open]);
  const toggle = () => {
    const next = !open;
    setOpen(next);
    onToggle?.(next);
  };
  return (
    <div class={`fold${open ? " open" : ""}`}>
      <button type="button" class="fold-b" aria-expanded={open} onClick={toggle}>
        <Icon name="chevron" size={14} />{title}
      </button>
      <div class="fold-c"><div ref={body} class="fold-i">{children}</div></div>
    </div>
  );
}

/* --------------------------------------------------------------- form grid */

type Span = 1 | 2 | 3;
const spanCls = (w: Span = 1) => (w === 1 ? "field" : `field w${w}`);

export function Sec({ title, list, children }: { title: string; list?: boolean; children: ComponentChildren }) {
  return (
    <section class={list ? "sec list" : "sec"}>
      <h2>{title}</h2>
      <div class="sec-b">{children}</div>
    </section>
  );
}

/** A labelled input. `w` is how many of the sheet's four columns it takes. */
export function Field({ label, hint, w, children }: { label: string; hint?: string; w?: Span; children: ComponentChildren }) {
  return (
    <label class={spanCls(w)}>
      <span class="lb">{label}{hint ? <em>{hint}</em> : null}</span>
      {children}
    </label>
  );
}

/** The same cell for controls that are not one input: segmented control, read-out, button. */
export function Cell({ label, w, children }: { label?: string; w?: Span; children: ComponentChildren }) {
  return (
    <div class={spanCls(w)}>
      {label ? <span class="lb">{label}</span> : <span class="lb gap" aria-hidden="true" />}
      {children}
    </div>
  );
}
