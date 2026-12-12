/**
 * A page holding unsaved work can ask to be told before the app navigates away. It answers a
 * navigation by keeping it and showing its own in-place prompt; the navigation is resumed (or
 * dropped) from there. No dialog is ever involved.
 */
export type LeaveGuard = (proceed: () => void) => boolean;

let guard: LeaveGuard | null = null;

/** Registers the guard (or, with null, removes it). Only one page holds unsaved work at a time. */
export function setLeaveGuard(g: LeaveGuard | null): void {
  guard = g;
}

/** The guard registered right now, to tell whether it is still yours. */
export const currentLeaveGuard = (): LeaveGuard | null => guard;

/** Offers a navigation to the guard; true when it was kept back (`proceed` runs it later). */
export function holdLeave(proceed: () => void): boolean {
  return guard !== null && guard(proceed);
}
