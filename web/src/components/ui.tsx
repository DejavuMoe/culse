import type { ComponentChildren, RefObject } from "preact";
import { useEffect, useLayoutEffect, useRef, useState } from "preact/hooks";
import { Icon, type IconName } from "./Icon";

/* ------------------------------------------------------------- shared hooks */

/**
 * Places the sliding thumb of a segmented control under its selected item.
 * Returns true once the first position is on screen, so the thumb only animates after that.
 */
export function useThumb(box: RefObject<HTMLElement | null>, selector = '[aria-checked="true"]'): boolean {
  const [live, setLive] = useState(false);
  const place = () => {
    const el = box.current;
    if (!el) return;
    const on = el.querySelector<HTMLElement>(selector);
    if (on) {
      el.style.setProperty("--x", `${on.offsetLeft}px`);
      el.style.setProperty("--w", `${on.offsetWidth}px`);
      el.dataset.has = "1";
    } else {
      delete el.dataset.has;
    }
  };
  useLayoutEffect(place);
  useEffect(() => {
    const el = box.current;
    if (!el) return;
    const ro = new ResizeObserver(place);
    ro.observe(el);
    const id = requestAnimationFrame(() => setLive(true));
    return () => { ro.disconnect(); cancelAnimationFrame(id); };
  }, []);
  return live;
}

/** Closes a popover on an outside press or Escape. */
function useDismiss(root: RefObject<HTMLElement | null>, open: boolean, close: () => void): void {
  useEffect(() => {
    if (!open) return;
    const down = (e: PointerEvent) => {
      if (root.current && !root.current.contains(e.target as Node)) close();
    };
    const key = (e: KeyboardEvent) => { if (e.key === "Escape") close(); };
    document.addEventListener("pointerdown", down, true);
    document.addEventListener("keydown", key);
    return () => {
      document.removeEventListener("pointerdown", down, true);
      document.removeEventListener("keydown", key);
    };
  }, [open]);
}

/** True when a popover of `need` px should open upwards from `el`. */
function opensUp(el: HTMLElement | null, need: number): boolean {
  if (!el) return false;
  const r = el.getBoundingClientRect();
  return window.innerHeight - r.bottom < need && r.top > need;
}

/* --------------------------------------------------------------- segmented */

export interface SegOption<T extends string> {
  value: T;
  label?: ComponentChildren;
  icon?: IconName;
  /** small count after the label */
  count?: number;
  /** accessible name and hover hint for icon-only items */
  tip?: string;
}

export function Seg<T extends string>({ value, options, onChange, label, class: cls }: {
  value: T;
  options: Array<SegOption<T>>;
  onChange: (v: T) => void;
  label: string;
  class?: string;
}) {
  const box = useRef<HTMLDivElement>(null);
  const live = useThumb(box);
  const step = (e: KeyboardEvent) => {
    const d = e.key === "ArrowRight" || e.key === "ArrowDown" ? 1 : e.key === "ArrowLeft" || e.key === "ArrowUp" ? -1 : 0;
    if (!d) return;
    e.preventDefault();
    const i = options.findIndex((o) => o.value === value);
    const next = options[(i + d + options.length) % options.length];
    onChange(next.value);
    requestAnimationFrame(() => box.current?.querySelector<HTMLElement>('[aria-checked="true"]')?.focus());
  };
  return (
    <div ref={box} class={`seg${live ? " live" : ""}${cls ? ` ${cls}` : ""}`} role="radiogroup" aria-label={label} onKeyDown={step}>
      <i class="seg-th" aria-hidden="true" />
      {options.map((o) => {
        const on = o.value === value;
        return (
          <button
            key={o.value}
            type="button"
            role="radio"
            aria-checked={on}
            aria-label={o.tip}
            data-tip={o.tip}
            tabIndex={on ? 0 : -1}
            class={o.icon && o.label === undefined ? "sq" : undefined}
            onClick={() => { if (!on) onChange(o.value); }}
          >
            {o.icon ? <Icon name={o.icon} size={14} /> : null}
            {o.label}
            {o.count !== undefined ? <span class="n">{o.count}</span> : null}
          </button>
        );
      })}
    </div>
  );
}

/* ------------------------------------------------------------------ select */

export interface SelectOption<T extends string> { value: T; label: string }

export function Select<T extends string>({ value, options, onChange, label, class: cls }: {
  value: T;
  options: Array<SelectOption<T>>;
  onChange: (v: T) => void;
  label: string;
  class?: string;
}) {
  const root = useRef<HTMLDivElement>(null);
  const [open, setOpen] = useState(false);
  const [up, setUp] = useState(false);
  const [hi, setHi] = useState(0);
  const cur = Math.max(0, options.findIndex((o) => o.value === value));
  useDismiss(root, open, () => setOpen(false));

  const show = () => {
    setHi(cur);
    setUp(opensUp(root.current, options.length * 30 + 16));
    setOpen(true);
  };
  const pick = (i: number) => {
    setOpen(false);
    if (options[i] && options[i].value !== value) onChange(options[i].value);
  };
  const key = (e: KeyboardEvent) => {
    if (e.key === "ArrowDown" || e.key === "ArrowUp") {
      e.preventDefault();
      if (!open) { show(); return; }
      const d = e.key === "ArrowDown" ? 1 : -1;
      setHi((h) => (h + d + options.length) % options.length);
    } else if (e.key === "Home" && open) {
      e.preventDefault(); setHi(0);
    } else if (e.key === "End" && open) {
      e.preventDefault(); setHi(options.length - 1);
    } else if ((e.key === "Enter" || e.key === " ") && open) {
      e.preventDefault(); pick(hi);
    } else if (e.key === "Tab") {
      setOpen(false);
    }
  };

  return (
    <div ref={root} class={`sel${open ? " open" : ""}${cls ? ` ${cls}` : ""}`}>
      <button
        type="button"
        class="sel-b"
        role="combobox"
        aria-haspopup="listbox"
        aria-expanded={open}
        aria-label={label}
        onClick={() => (open ? setOpen(false) : show())}
        onKeyDown={key}
      >
        <span class="sel-v">
          {options.map((o, i) => <span key={o.value} class={i === cur ? "on" : undefined} aria-hidden={i !== cur}>{o.label}</span>)}
        </span>
        <Icon name="sort" size={12} />
      </button>
      {open ? (
        <ul class={`sel-m${up ? " up" : ""}`} role="listbox" aria-label={label}>
          {options.map((o, i) => (
            <li
              key={o.value}
              role="option"
              aria-selected={o.value === value}
              class={i === hi ? "hi" : undefined}
              onPointerEnter={() => setHi(i)}
              onPointerDown={(e) => { e.preventDefault(); pick(i); }}
            >
              <span>{o.label}</span>
              {o.value === value ? <Icon name="check" size={13} /> : null}
            </li>
          ))}
        </ul>
      ) : null}
    </div>
  );
}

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

/** A date typed as YYYY-MM-DD or picked from a small calendar. Empty means "no date". */
export function DateField({ value, onChange, label, placeholder }: {
  value: string;
  onChange: (v: string) => void;
  label: string;
  placeholder?: string;
}) {
  const root = useRef<HTMLDivElement>(null);
  const [open, setOpen] = useState(false);
  const [up, setUp] = useState(false);
  const [text, setText] = useState(value);
  const [bad, setBad] = useState(false);
  const today = new Date();
  const sel = parseIso(value);
  const [view, setView] = useState({ y: sel?.y ?? today.getFullYear(), m: sel?.m ?? today.getMonth() });
  useEffect(() => { setText(value); setBad(false); }, [value]);
  useDismiss(root, open, () => setOpen(false));

  const commit = (raw: string) => {
    if (raw.trim() === "") { setBad(false); if (value) onChange(""); return; }
    const p = parseIso(raw);
    if (!p) { setBad(true); return; }
    setBad(false);
    const next = isoOf(p.y, p.m, p.d);
    setText(next);
    if (next !== value) onChange(next);
  };
  const toggle = () => {
    if (open) { setOpen(false); return; }
    const p = parseIso(value);
    setView({ y: p?.y ?? today.getFullYear(), m: p?.m ?? today.getMonth() });
    setUp(opensUp(root.current, 300));
    setOpen(true);
  };
  const shift = (months: number) => setView((v) => {
    const d = new Date(v.y, v.m + months, 1);
    return { y: d.getFullYear(), m: d.getMonth() };
  });
  const choose = (v: string) => { setOpen(false); if (v !== value) onChange(v); };

  // Always six weeks, so the popover keeps its height from month to month.
  const lead = (new Date(view.y, view.m, 1).getDay() + 6) % 7;
  const days = new Date(view.y, view.m + 1, 0).getDate();
  const cells = Array.from({ length: 42 }, (_, i) => (i >= lead && i < lead + days ? i - lead + 1 : 0));
  const isToday = (d: number) => view.y === today.getFullYear() && view.m === today.getMonth() && d === today.getDate();
  const isSel = (d: number) => !!sel && sel.y === view.y && sel.m === view.m && sel.d === d;

  return (
    <div ref={root} class={`date${open ? " open" : ""}`}>
      <input
        class="input mono"
        inputMode="numeric"
        aria-label={label}
        aria-invalid={bad}
        placeholder={placeholder}
        value={text}
        onInput={(e) => { setText(e.currentTarget.value); setBad(false); }}
        onBlur={(e) => commit(e.currentTarget.value)}
        onKeyDown={(e) => { if (e.key === "Enter") { e.preventDefault(); commit(e.currentTarget.value); } }}
      />
      <button type="button" class="date-b" aria-label="打开日历" aria-expanded={open} onClick={toggle}>
        <Icon name="cal" size={14} />
      </button>
      {open ? (
        <div class={`cal${up ? " up" : ""}`} role="dialog" aria-label={label}>
          <div class="cal-h">
            <button type="button" aria-label="上一年" onClick={() => shift(-12)}><Icon name="prev2" size={14} /></button>
            <button type="button" aria-label="上个月" onClick={() => shift(-1)}><Icon name="prev" size={14} /></button>
            <span class="cal-t">{view.y} 年 {view.m + 1} 月</span>
            <button type="button" aria-label="下个月" onClick={() => shift(1)}><Icon name="next" size={14} /></button>
            <button type="button" aria-label="下一年" onClick={() => shift(12)}><Icon name="next2" size={14} /></button>
          </div>
          <div class="cal-g">
            {WEEK.map((w) => <span key={w} class="cal-w">{w}</span>)}
            {cells.map((d, i) => d === 0 ? <span key={i} /> : (
              <button
                key={i}
                type="button"
                class={`${isSel(d) ? "on" : ""}${isToday(d) ? " now" : ""}`}
                aria-pressed={isSel(d)}
                onClick={() => choose(isoOf(view.y, view.m, d))}
              >{d}</button>
            ))}
          </div>
          <div class="cal-f">
            <button type="button" onClick={() => choose("")}>清除</button>
            <button type="button" onClick={() => choose(isoOf(today.getFullYear(), today.getMonth(), today.getDate()))}>今天</button>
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

/* ------------------------------------------------- actions answer in place */

const DONE_MS = 2000;

const ERRORS: Record<string, string> = {
  "HTTP 401": "登录已过期，请重新登录",
  auth_required: "登录已过期，请重新登录",
  forbidden: "没有权限",
  rate_limited: "尝试次数过多，请稍后再试",
  bad_json: "请求格式不正确",
  bad_node_id: "节点 ID 只能包含字母、数字和 -",
  invalid_node: "节点不存在",
  invalid_traffic: "流量数值不正确",
  invalid_priority: "优先级填 -9999 到 9999 的整数",
  save_failed: "Hub 没能写入数据库",
  token_failed: "Hub 没能生成 Token",
  bad_range: "不支持这个时间范围",
  invalid_credentials: "用户名或密码不正确",
  invalid_password: "密码不符合要求",
  invalid_url: "链接无效，需要 http 或 https 直链",
  https_unsupported: "这个 Hub 没有编译 TLS，只能用 http 链接",
  download_running: "已有下载在进行",
  download_start_failed: "无法开始下载",
  invalid_username: "用户名只能包含字母、数字和 . _ -",
  missing_targets: "没有可保存的目标",
  not_found: "不存在",
  "Failed to fetch": "连不上 Hub"
};

export const errText = (e: unknown): string => {
  const raw = e instanceof Error ? e.message : String(e);
  return ERRORS[raw] ?? raw;
};

export interface Action {
  phase: "idle" | "busy" | "done" | "failed";
  message: string;
  /** Runs fn; resolves true on success. The outcome shows on the button and in the note beside it. */
  run: (fn: () => Promise<unknown>) => Promise<boolean>;
  fail: (message: string) => void;
  reset: () => void;
}

export function useAction(): Action {
  const [st, setSt] = useState<{ phase: Action["phase"]; message: string }>({ phase: "idle", message: "" });
  const timer = useRef(0);
  const alive = useRef(true);
  useEffect(() => () => { alive.current = false; clearTimeout(timer.current); }, []);
  const set = (phase: Action["phase"], message = "") => { if (alive.current) setSt({ phase, message }); };
  return {
    ...st,
    run: async (fn) => {
      clearTimeout(timer.current);
      set("busy");
      try {
        await fn();
        set("done");
        timer.current = window.setTimeout(() => set("idle"), DONE_MS);
        return true;
      } catch (e) {
        set("failed", errText(e));
        return false;
      }
    },
    fail: (message) => { clearTimeout(timer.current); set("failed", message); },
    reset: () => { clearTimeout(timer.current); set("idle"); }
  };
}

/** The error of a failed action, in the row where it was triggered. Takes no space while idle. */
export function ActionNote({ action }: { action: Action }) {
  return action.phase === "failed"
    ? <span class="note err" role="alert">{action.message}</span>
    : <span class="note" aria-hidden="true" />;
}

/**
 * A button that reports its own result: dims while running, then shows a check and `done` for two seconds.
 * Both labels share one grid cell, so the button never changes width.
 */
export function ActionButton({ action, children, done, class: cls = "btn", type = "button", disabled, onClick }: {
  action: Action;
  children: ComponentChildren;
  done: string;
  class?: string;
  type?: "button" | "submit";
  disabled?: boolean;
  onClick?: () => void;
}) {
  const ok = action.phase === "done";
  return (
    <button
      type={type}
      class={`${cls} swap${ok ? " is-done" : ""}`}
      aria-busy={action.phase === "busy"}
      disabled={disabled || action.phase === "busy"}
      onClick={onClick}
    >
      <span class="swap-a" aria-hidden={ok}>{children}</span>
      <span class="swap-b" aria-hidden={!ok}><Icon name="check" size={14} />{done}</span>
      <span class="sr" role="status">{ok ? done : ""}</span>
    </button>
  );
}

/* --------------------------------------------------- armed (two-press) button */

const ARMED_MS = 4000;
const GUARD_MS = 350;

/**
 * Destructive action without a dialog: the first press arms the button (solid red, a bar drains for
 * four seconds), the second press runs it. It stands down on timeout, Escape or blur, and ignores a
 * second press that comes within 350 ms of the first, so a double-click cannot delete anything.
 */
export function ArmedButton({ label, confirm, hint, onConfirm, class: cls = "btn" }: {
  label: string;
  confirm: string;
  /** shown beside the button while armed: names what will be removed */
  hint?: string;
  onConfirm: () => Promise<unknown>;
  class?: string;
}) {
  const [armed, setArmed] = useState(false);
  const [busy, setBusy] = useState(false);
  const since = useRef(0);
  const timer = useRef(0);
  const alive = useRef(true);
  useEffect(() => () => { alive.current = false; clearTimeout(timer.current); }, []);
  const standDown = () => { clearTimeout(timer.current); if (alive.current) setArmed(false); };
  // Safari does not focus a button on click, so blur and the button's own keydown are not enough:
  // while armed, Escape anywhere and a press anywhere else also stand it down.
  const btn = useRef<HTMLButtonElement>(null);
  useEffect(() => {
    if (!armed || busy) return;
    const key = (e: KeyboardEvent) => { if (e.key === "Escape") standDown(); };
    const down = (e: PointerEvent) => { if (btn.current && !btn.current.contains(e.target as Node)) standDown(); };
    document.addEventListener("keydown", key);
    document.addEventListener("pointerdown", down, true);
    return () => {
      document.removeEventListener("keydown", key);
      document.removeEventListener("pointerdown", down, true);
    };
  }, [armed, busy]);
  const press = async () => {
    if (busy) return;
    if (!armed) {
      since.current = performance.now();
      setArmed(true);
      timer.current = window.setTimeout(standDown, ARMED_MS);
      return;
    }
    if (performance.now() - since.current < GUARD_MS) return;
    clearTimeout(timer.current);
    setBusy(true);
    try { await onConfirm(); } catch { /* the caller reports failures in place */ }
    if (alive.current) { setBusy(false); setArmed(false); }
  };
  return (
    <span class="arm-w">
      <button
        ref={btn}
        type="button"
        class={`${cls} danger arm swap${armed ? " armed is-done" : ""}`}
        aria-busy={busy}
        onClick={press}
        onBlur={() => { if (!busy) standDown(); }}
      >
        <span class="swap-a" aria-hidden={armed}>{label}</span>
        <span class="swap-b" aria-hidden={!armed}>{confirm}</span>
        {armed && !busy ? <i class="arm-bar" aria-hidden="true" /> : null}
      </button>
      {hint ? <span class={`arm-h${armed ? " on" : ""}`} aria-live="polite">{armed ? hint : ""}</span> : null}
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

/** Icon button: the sheets fade out and a check draws itself in. If the clipboard is refused, the text gets selected instead. */
export function CopyIcon({ text, label }: { text: string; label: string }) {
  const [ok, setOk] = useState(false);
  const timer = useRef(0);
  useEffect(() => () => clearTimeout(timer.current), []);
  const press = async (e: MouseEvent) => {
    e.stopPropagation();
    const btn = e.currentTarget as HTMLElement;
    if (await copyText(text)) {
      setOk(true);
      clearTimeout(timer.current);
      timer.current = window.setTimeout(() => setOk(false), 1400);
    } else if (btn.previousElementSibling) {
      getSelection()?.selectAllChildren(btn.previousElementSibling);
    }
  };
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
export function CopyButton({ text, target }: { text: string; target: RefObject<HTMLElement | null> }) {
  const [state, setState] = useState<"" | "ok" | "manual">("");
  const timer = useRef(0);
  useEffect(() => () => clearTimeout(timer.current), []);
  const press = async () => {
    const ok = await copyText(text);
    if (!ok && target.current) getSelection()?.selectAllChildren(target.current);
    setState(ok ? "ok" : "manual");
    clearTimeout(timer.current);
    timer.current = window.setTimeout(() => setState(""), 2400);
  };
  return (
    <button type="button" class={`btn swap${state ? " is-done" : ""}`} onClick={press}>
      <span class="swap-a" aria-hidden={!!state}><Icon name="copy" size={14} />复制</span>
      <span class="swap-b" aria-hidden={!state}>{state === "manual" ? "已选中，请手动复制" : <><Icon name="check" size={14} />已复制</>}</span>
    </button>
  );
}

/* -------------------------------------------------------------- disclosure */

export function Fold({ title, children }: { title: string; children: ComponentChildren }) {
  const [open, setOpen] = useState(false);
  const body = useRef<HTMLDivElement>(null);
  useLayoutEffect(() => { if (body.current) body.current.inert = !open; }, [open]);
  return (
    <div class={`fold${open ? " open" : ""}`}>
      <button type="button" class="fold-b" aria-expanded={open} onClick={() => setOpen(!open)}>
        <Icon name="chevron" size={14} />{title}
      </button>
      <div class="fold-c"><div ref={body} class="fold-i">{children}</div></div>
    </div>
  );
}

/* --------------------------------------------------------------- form grid */

export type Span = 1 | 2 | 3 | 4;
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
