import { Component, type ComponentChildren, type FunctionComponent, type RefObject } from "preact";
import { useEffect, useId, useLayoutEffect, useRef, useState } from "preact/hooks";
import { Icon, type IconName } from "./Icon";

/** Lightweight shallow memo without importing preact/compat. */
export function memo<P extends object>(
  fn: FunctionComponent<P>,
  equal?: (prev: P, next: P) => boolean
): FunctionComponent<P> {
  return class extends Component<P> {
    shouldComponentUpdate(next: P): boolean {
      if (equal) return !equal(this.props, next);
      const a = this.props as Record<string, unknown>;
      const b = next as Record<string, unknown>;
      for (const k in a) if (a[k] !== b[k]) return true;
      for (const k in b) if (!(k in a)) return true;
      return false;
    }
    render(props: P) {
      return fn(props);
    }
  } as unknown as FunctionComponent<P>;
}

/* ------------------------------------------------------------- shared hooks */

/**
 * Places the sliding thumb of a segmented control under its selected item.
 * Returns true once the first position is on screen, so the thumb only animates after that.
 * Gated on `dep` (and container resize) so unrelated parent ticks never force layout reflows.
 */
export function useThumb(box: RefObject<HTMLElement | null>, selector = '[aria-checked="true"]', dep?: unknown): boolean {
  const [live, setLive] = useState(false);
  const last = useRef({ x: -1, w: -1, has: false });
  const selRef = useRef(selector);
  selRef.current = selector;

  const place = () => {
    const el = box.current;
    if (!el) return;
    const on = el.querySelector<HTMLElement>(selRef.current);
    if (on) {
      const x = on.offsetLeft;
      const w = on.offsetWidth;
      if (last.current.x !== x || last.current.w !== w || !last.current.has) {
        last.current = { x, w, has: true };
        el.style.setProperty("--x", `${x}px`);
        el.style.setProperty("--w", `${w}px`);
        el.dataset.has = "1";
      }
    } else if (last.current.has) {
      last.current = { x: -1, w: -1, has: false };
      delete el.dataset.has;
    }
  };

  useLayoutEffect(place, [dep, selector]);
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
export function useDismiss(root: RefObject<HTMLElement | null>, open: boolean, close: () => void): void {
  const closeRef = useRef(close);
  closeRef.current = close;
  useEffect(() => {
    if (!open) return;
    const down = (e: PointerEvent) => {
      if (root.current && !root.current.contains(e.target as Node)) closeRef.current();
    };
    const key = (e: KeyboardEvent) => {
      if (e.key === "Escape") {
        e.stopPropagation();
        closeRef.current();
      }
    };
    document.addEventListener("pointerdown", down, true);
    document.addEventListener("keydown", key);
    return () => {
      document.removeEventListener("pointerdown", down, true);
      document.removeEventListener("keydown", key);
    };
  }, [open]);
}

/** Computes whether a popover of `(needW, needH)` should flip upwards or right-align to stay inside the viewport. */
export function popoverPos(el: HTMLElement | null, needW: number, needH: number): { up: boolean; end: boolean } {
  if (!el) return { up: false, end: false };
  const r = el.getBoundingClientRect();
  return {
    up: window.innerHeight - r.bottom < needH && r.top > needH,
    end: r.left + needW > window.innerWidth - 8 && r.right - needW >= 8
  };
}

/* --------------------------------------------------------------- segmented */

interface SegOption<T extends string> {
  value: T;
  label?: ComponentChildren;
  icon?: IconName;
  /** accessible name and hover hint for icon-only items */
  tip?: string;
  tipAlign?: "start" | "end";
}

export function Seg<T extends string>({ value, options, onChange, label }: {
  value: T;
  options: Array<SegOption<T>>;
  onChange: (v: T) => void;
  label: string;
}) {
  const box = useRef<HTMLDivElement>(null);
  const live = useThumb(box, '[aria-checked="true"]', `${value}:${options.length}`);
  const step = (e: KeyboardEvent) => {
    const d = e.key === "ArrowRight" || e.key === "ArrowDown" ? 1 : e.key === "ArrowLeft" || e.key === "ArrowUp" ? -1 : 0;
    if (!d || options.length === 0) return;
    e.preventDefault();
    const i = options.findIndex((o) => o.value === value);
    const next = options[(i + d + options.length) % options.length];
    onChange(next.value);
    requestAnimationFrame(() => box.current?.querySelector<HTMLElement>('[aria-checked="true"]')?.focus());
  };
  return (
    <div ref={box} class={`seg${live ? " live" : ""}`} role="radiogroup" aria-label={label} onKeyDown={step}>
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
            data-tip-align={o.tipAlign}
            tabIndex={on ? 0 : -1}
            class={o.icon && o.label === undefined ? "sq" : undefined}
            onClick={() => { if (!on) onChange(o.value); }}
          >
            {o.icon ? <Icon name={o.icon} size={14} /> : null}
            {o.label}
          </button>
        );
      })}
    </div>
  );
}

/* ------------------------------------------------------------------ select */

interface SelectOption<T extends string> { value: T; label: string }

type SelectPopover =
  | { kind: "closed" }
  | { kind: "open"; up: boolean; end: boolean; activeIndex: number };

export function Select<T extends string>({ value, options, onChange, label }: {
  value: T;
  options: Array<SelectOption<T>>;
  onChange: (v: T) => void;
  label: string;
}) {
  const root = useRef<HTMLDivElement>(null);
  const listId = useId();
  const [pop, setPop] = useState<SelectPopover>({ kind: "closed" });
  const cur = Math.max(0, options.findIndex((o) => o.value === value));
  const open = pop.kind === "open";
  useDismiss(root, open, () => setPop({ kind: "closed" }));

  const show = () => {
    if (options.length === 0) return;
    const minW = Math.max(root.current?.offsetWidth ?? 120, 120);
    const { up, end } = popoverPos(root.current, minW, options.length * 30 + 16);
    setPop({ kind: "open", up, end, activeIndex: cur });
  };
  const pick = (i: number) => {
    setPop({ kind: "closed" });
    if (options[i] && options[i].value !== value) onChange(options[i].value);
  };
  const key = (e: KeyboardEvent) => {
    if (options.length === 0) return;
    if (e.key === "ArrowDown" || e.key === "ArrowUp") {
      e.preventDefault();
      if (pop.kind !== "open") { show(); return; }
      const d = e.key === "ArrowDown" ? 1 : -1;
      setPop({ ...pop, activeIndex: (pop.activeIndex + d + options.length) % options.length });
    } else if (e.key === "Home" && pop.kind === "open") {
      e.preventDefault();
      setPop({ ...pop, activeIndex: 0 });
    } else if (e.key === "End" && pop.kind === "open") {
      e.preventDefault();
      setPop({ ...pop, activeIndex: options.length - 1 });
    } else if ((e.key === "Enter" || e.key === " ") && pop.kind === "open") {
      e.preventDefault();
      pick(pop.activeIndex);
    } else if (e.key === "Tab" && pop.kind === "open") {
      setPop({ kind: "closed" });
    }
  };

  const activeId = pop.kind === "open" ? `${listId}-${pop.activeIndex}` : undefined;

  return (
    <div ref={root} class={`sel${open ? " open" : ""}`}>
      <button
        type="button"
        class="sel-b"
        role="combobox"
        aria-haspopup="listbox"
        aria-expanded={open}
        aria-controls={open ? listId : undefined}
        aria-activedescendant={activeId}
        aria-label={label}
        onClick={() => (open ? setPop({ kind: "closed" }) : show())}
        onKeyDown={key}
      >
        <span class="sel-v">
          {options.map((o, i) => <span key={o.value} class={i === cur ? "on" : undefined} aria-hidden={i !== cur}>{o.label}</span>)}
        </span>
        <Icon name="sort" size={12} />
      </button>
      {pop.kind === "open" ? (
        <ul id={listId} class={`sel-m${pop.up ? " up" : ""}${pop.end ? " end" : ""}`} role="listbox" aria-label={label}>
          {options.map((o, i) => (
            <li
              id={`${listId}-${i}`}
              key={o.value}
              role="option"
              aria-selected={o.value === value}
              class={i === pop.activeIndex ? "hi" : undefined}
              onPointerEnter={() => setPop((p) => (p.kind === "open" ? { ...p, activeIndex: i } : p))}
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

function errText(e: unknown): string {
  const raw = e instanceof Error ? e.message : String(e);
  return ERRORS[raw] ?? raw;
}

type ActionState =
  | { phase: "idle" }
  | { phase: "busy" }
  | { phase: "done" }
  | { phase: "failed"; message: string };

export interface Action {
  readonly state: ActionState;
  readonly phase: ActionState["phase"];
  readonly message: string;
  /** Runs fn if not already busy; resolves true on success. */
  run: (fn: () => Promise<unknown>) => Promise<boolean>;
  fail: (message: string) => void;
  reset: () => void;
}

export function useAction(): Action {
  const [st, setSt] = useState<ActionState>({ phase: "idle" });
  const busy = useRef(false);
  const runId = useRef(0);
  const timer = useRef(0);
  const alive = useRef(true);

  useEffect(() => {
    alive.current = true;
    return () => { alive.current = false; clearTimeout(timer.current); };
  }, []);

  const commit = (next: ActionState) => { if (alive.current) setSt(next); };

  return {
    state: st,
    phase: st.phase,
    message: st.phase === "failed" ? st.message : "",
    run: async (fn) => {
      if (busy.current) return false;
      busy.current = true;
      const mine = ++runId.current;
      clearTimeout(timer.current);
      commit({ phase: "busy" });
      try {
        await fn();
        if (mine === runId.current) {
          commit({ phase: "done" });
          timer.current = window.setTimeout(() => {
            if (mine === runId.current) commit({ phase: "idle" });
          }, DONE_MS);
        }
        return true;
      } catch (e) {
        if (mine === runId.current) commit({ phase: "failed", message: errText(e) });
        return false;
      } finally {
        if (mine === runId.current) busy.current = false;
      }
    },
    fail: (message) => {
      runId.current++;
      busy.current = false;
      clearTimeout(timer.current);
      commit({ phase: "failed", message });
    },
    reset: () => {
      runId.current++;
      busy.current = false;
      clearTimeout(timer.current);
      commit({ phase: "idle" });
    }
  };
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
