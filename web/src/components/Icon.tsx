import type { JSX } from "preact";

/** Stroke icons on a 24-unit grid, drawn at 1.5px so they sit with 13px text. */
const PATHS: Record<string, JSX.Element> = {
  down: <path d="M12 4.5v15M6.5 14l5.5 5.5 5.5-5.5" />,
  up: <path d="M12 19.5v-15M6.5 10 12 4.5l5.5 5.5" />,
  back: <path d="M19.5 12h-15M10 6.5 4.5 12l5.5 5.5" />,
  search: <><circle cx="11" cy="11" r="6.5" /><path d="m20 20-4.4-4.4" /></>,
  sun: <><circle cx="12" cy="12" r="3.75" /><path d="M12 2.75v1.75M12 19.5v1.75M4.5 12H2.75M21.25 12H19.5M5.46 5.46l1.24 1.24M17.3 17.3l1.24 1.24M5.46 18.54l1.24-1.24M17.3 6.7l1.24-1.24" /></>,
  moon: <path d="M19.9 14.6A8 8 0 0 1 9.4 4.1a8 8 0 1 0 10.5 10.5Z" />,
  auto: <><circle cx="12" cy="12" r="8.25" /><path d="M12 3.75a8.25 8.25 0 0 1 0 16.5Z" fill="currentColor" stroke="none" /></>,
  login: <path d="M14 4.5h3.5a2 2 0 0 1 2 2v11a2 2 0 0 1-2 2H14M10 8l4 4-4 4M14 12H4.5" />,
  logout: <path d="M10 4.5H6.5a2 2 0 0 0-2 2v11a2 2 0 0 0 2 2H10M15 8l4 4-4 4M19 12H9.5" />,
  grid: <><rect x="4.5" y="4.5" width="6" height="6" rx="1.25" /><rect x="13.5" y="4.5" width="6" height="6" rx="1.25" /><rect x="4.5" y="13.5" width="6" height="6" rx="1.25" /><rect x="13.5" y="13.5" width="6" height="6" rx="1.25" /></>,
  rows: <path d="M4.5 6.5h15M4.5 12h15M4.5 17.5h15" />,
  x: <path d="m6.5 6.5 11 11M17.5 6.5l-11 11" />,
  plus: <path d="M12 5.5v13M5.5 12h13" />,
  copy: <><rect x="8.5" y="8.5" width="11" height="11" rx="2" /><path d="M15.5 8.5V6.5a2 2 0 0 0-2-2h-7a2 2 0 0 0-2 2v7a2 2 0 0 0 2 2h2" /></>,
  download: <path d="M12 4.5v10.5M7.5 10.5 12 15l4.5-4.5M5 19.5h14" />,
  chevron: <path d="m7.5 10 4.5 4.5 4.5-4.5" />,
  sort: <path d="m8 9.5 4-4 4 4M8 14.5l4 4 4-4" />,
  check: <path d="m5.5 12.5 4.5 4.5 8.5-9.5" />,
  cal: <><rect x="4.5" y="6" width="15" height="13.5" rx="2.25" /><path d="M4.5 10.5h15M8.5 4v3.5M15.5 4v3.5" /></>,
  prev: <path d="m14 7-5 5 5 5" />,
  next: <path d="m10 7 5 5-5 5" />,
  prev2: <path d="m12.5 7-5 5 5 5M17.5 7l-5 5 5 5" />,
  next2: <path d="m11.5 7 5 5-5 5M6.5 7l5 5-5 5" />
};

export type IconName = keyof typeof PATHS;

/**
 * The mark: three arc segments forming the letter c, the same segmented language as the usage
 * meters, with the reading point in the opening. While `live` is false (the live socket is down)
 * the point turns amber; pass nothing where the mark is decoration only.
 */
export function Logo({ live = true, size = 22 }: { live?: boolean; size?: number }) {
  return (
    <svg class={live ? "logo live" : "logo"} width={size} height={size} viewBox="0 0 24 24" fill="none" aria-hidden="true">
      <path
        d="M16.68 6.01A7.6 7.6 0 0 0 7.97 5.55M5.85 7.53A7.6 7.6 0 0 0 5.85 16.47M7.97 18.45A7.6 7.6 0 0 0 16.68 17.99"
        stroke="currentColor"
        stroke-width="2.7"
        stroke-linecap="round"
      />
      <circle class="logo-p" cx="19.4" cy="12" r="2.3" />
    </svg>
  );
}

export function Icon({ name, size = 15, class: cls }: { name: IconName; size?: number; class?: string }) {
  return (
    <svg
      class={cls ? `ic ${cls}` : "ic"}
      width={size}
      height={size}
      viewBox="0 0 24 24"
      fill="none"
      stroke="currentColor"
      stroke-width="1.6"
      stroke-linecap="round"
      stroke-linejoin="round"
      aria-hidden="true"
    >
      {PATHS[name]}
    </svg>
  );
}
