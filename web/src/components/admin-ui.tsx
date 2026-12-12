import type { ComponentChildren, RefObject } from "preact";
import { useEffect, useLayoutEffect, useRef, useState } from "preact/hooks";
import { Icon } from "./Icon";
import { popoverPos, useDismiss, type Action } from "./ui";
import { addMonths, calendarKey, type Ymd } from "../form";
import { currentLeaveGuard, setLeaveGuard, type LeaveGuard } from "../guard";
import { admin } from "../i18n/admin";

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

type DateDraft =
  | { kind: "clean" }
  | { kind: "editing"; text: string }
  | { kind: "invalid"; text: string };

type CalPopover =
  | { kind: "closed" }
  | { kind: "open"; up: boolean; end: boolean; cur: Ymd };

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
    const { up, end } = popoverPos(root.current, 256, 300);
    kbd.current = true;
    setPop({ kind: "open", up, end, cur: p ?? { y: today.getFullYear(), m: today.getMonth(), d: today.getDate() } });
  };

  const shift = (months: number) => setPop((cur) => cur.kind === "open" ? { ...cur, cur: addMonths(cur.cur, months) } : cur);

  // The grid is one tab stop: arrows move a roving cursor, and focus follows it after a key
  const kbd = useRef(false);
  const grid = useRef<HTMLDivElement>(null);
  useEffect(() => {
    if (!kbd.current || pop.kind !== "open") return;
    kbd.current = false;
    grid.current?.querySelector<HTMLButtonElement>("button[tabindex='0']")?.focus();
  });
  const onGridKey = (e: KeyboardEvent) => {
    if (pop.kind !== "open" || e.altKey || e.ctrlKey || e.metaKey) return;
    const next = calendarKey(pop.cur, e.key);
    if (!next) return;
    e.preventDefault();
    kbd.current = true;
    setPop({ ...pop, cur: next });
  };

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
    const lead = (new Date(pop.cur.y, pop.cur.m, 1).getDay() + 6) % 7;
    const days = new Date(pop.cur.y, pop.cur.m + 1, 0).getDate();
    cells = Array.from({ length: 42 }, (_, i) => (i >= lead && i < lead + days ? i - lead + 1 : 0));
  }
  const t = admin().cal;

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
      <button ref={trigger} type="button" class="date-b" aria-label={t.open} aria-expanded={open} onClick={toggle}>
        <Icon name="cal" size={14} />
      </button>
      {pop.kind === "open" && cells ? (
        <div class={`cal${pop.up ? " up" : ""}${pop.end ? " end" : ""}`} role="group" aria-label={label}>
          <div class="cal-h">
            <button type="button" aria-label={t.prevYear} onClick={() => shift(-12)}><Icon name="prev2" size={14} /></button>
            <button type="button" aria-label={t.prevMonth} onClick={() => shift(-1)}><Icon name="prev" size={14} /></button>
            <span class="cal-t">{t.title(pop.cur.y, pop.cur.m)}</span>
            <button type="button" aria-label={t.nextMonth} onClick={() => shift(1)}><Icon name="next" size={14} /></button>
            <button type="button" aria-label={t.nextYear} onClick={() => shift(12)}><Icon name="next2" size={14} /></button>
          </div>
          <div class="cal-g" ref={grid} onKeyDown={onGridKey}>
            {t.week.map((w, i) => <span key={i} class="cal-w">{w}</span>)}
            {cells.map((d, i) => d === 0 ? <span key={i} /> : (() => {
              const isSel = !!sel && sel.y === pop.cur.y && sel.m === pop.cur.m && sel.d === d;
              const isToday = pop.cur.y === todayY && pop.cur.m === todayM && d === todayD;
              return (
                <button
                  key={i}
                  type="button"
                  class={`${isSel ? "on" : ""}${isToday ? " now" : ""}`}
                  aria-pressed={isSel}
                  tabIndex={d === pop.cur.d ? 0 : -1}
                  onClick={() => choose(isoOf(pop.cur.y, pop.cur.m, d))}
                >{d}</button>
              );
            })())}
          </div>
          <div class="cal-f">
            <button type="button" onClick={() => choose("")}>{t.clear}</button>
            <button type="button" onClick={() => choose(isoOf(todayY, todayM, todayD))}>{t.today}</button>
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

/** The footer's answer slot: a failure, else the notice that a navigation is held back. Empty, it is only the row's spacer. */
export function SheetNote({ failure, held, hint }: { failure: string; held: boolean; /** what an armed button would do, while one is armed */ hint?: string }) {
  if (failure) return <span class="note err" role="alert">{failure}</span>;
  if (held) return <span class="note held" role="status">{admin().unsaved}</span>;
  if (hint) return <span class="note held" aria-live="polite">{hint}</span>;
  return <span class="note" aria-hidden="true" />;
}

/**
 * Unsaved changes on a sheet. While `dirty`, closing the tab raises the browser's own prompt and an
 * in-app navigation is held back: `held` turns true so the footer can offer "discard" and "save"
 * in the row it already has. `saveThenLeave` wraps a save: when it succeeds the held navigation goes on.
 */
export function useLeaveGuard(dirty: boolean) {
  const [held, setHeld] = useState(false);
  const pending = useRef<(() => void) | null>(null);

  useEffect(() => {
    if (!dirty) return;
    const hold: LeaveGuard = (proceed) => {
      pending.current = proceed;
      setHeld(true);
      return true;
    };
    setLeaveGuard(hold);
    const onUnload = (e: BeforeUnloadEvent) => { e.preventDefault(); e.returnValue = ""; };
    window.addEventListener("beforeunload", onUnload);
    return () => {
      if (currentLeaveGuard() === hold) setLeaveGuard(null);
      window.removeEventListener("beforeunload", onUnload);
      pending.current = null;
      setHeld(false);
    };
  }, [dirty]);

  const stay = () => { pending.current = null; setHeld(false); };

  // Escape puts the prompt away and leaves the sheet as it is
  useEffect(() => {
    if (!held) return;
    const key = (e: KeyboardEvent) => { if (e.key === "Escape") stay(); };
    document.addEventListener("keydown", key);
    return () => document.removeEventListener("keydown", key);
  }, [held]);

  const resume = (go: () => void) => {
    setLeaveGuard(null);
    pending.current = null;
    setHeld(false);
    go();
  };

  return {
    held,
    /** drop the unsaved changes and go where the held navigation was headed */
    discard: () => { const go = pending.current; if (go) resume(go); },
    stay,
    saveThenLeave: async (save: () => Promise<boolean>): Promise<boolean> => {
      const go = pending.current;
      const ok = await save();
      if (ok && go) resume(go);
      return ok;
    }
  };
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
export function ArmedButton({ label, confirm, hint, onEngage, disabled, onConfirm, class: cls = "btn" }: {
  label: string;
  confirm: string;
  /** shown beside the button while armed: names what will be removed */
  hint?: string;
  /** told when the button is armed or stands down, for a caller that shows the hint elsewhere */
  onEngage?: (engaged: boolean) => void;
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

  // Safari does not focus a button on click, so blur alone is not enough: reuse shared useDismiss.
  const isArmed = st.kind === "armed";
  const isBusy = st.kind === "busy";
  useDismiss(btn, isArmed, standDown);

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
  const told = useRef(false);
  useEffect(() => {
    if (told.current === engaged) return;
    told.current = engaged;
    onEngage?.(engaged);
  }, [engaged]);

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
  const t = admin().copy;
  return (
    <button type="button" class={`cp${ok ? " ok" : ""}`} aria-label={ok ? t.copied : t.copyWhat(label)} onClick={press}>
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
  const t = admin().copy;
  const statusText = state === "selected" ? t.selectedHint : state === "copied" ? t.copied : "";
  // Every label is icon + short text, so the button is as wide as "Copy" needs, not as the fallback.
  return (
    <button type="button" class={`btn swap${active ? " is-done" : ""}`} onClick={press}>
      <span class="swap-a" aria-hidden={active}><Icon name="copy" size={14} />{t.copy}</span>
      <span class="swap-b" aria-hidden={!active}><Icon name="check" size={14} />{state === "selected" ? t.selected : t.copied}</span>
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
export function Field({ label, hint, error, w, children }: { label: string; hint?: string; /** takes the hint's place, in the error colour */ error?: string; w?: Span; children: ComponentChildren }) {
  return (
    <label class={spanCls(w)}>
      <span class="lb">{label}{error ? <em class="err" role="alert">{error}</em> : hint ? <em>{hint}</em> : null}</span>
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
