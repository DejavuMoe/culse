import { storageDel, storageGet, storageSet } from "../theme";

/**
 * Two languages, chosen per visitor: a stored choice wins, otherwise the first language in the
 * browser's list that culse speaks, otherwise English. Every catalog reads the current language
 * when called, so the tree renders in whatever language App set before rendering it.
 */
export type Lang = "zh" | "en";
/** "auto" follows the browser's language list. */
export type LangPref = "auto" | Lang;

const PREF_KEY = "culse.lang";
let cur: Lang = "zh";

export const lang = (): Lang => cur;

/** BCP 47 tag for `<html lang>` and Intl. */
export const langTag = (l: Lang = cur): string => (l === "zh" ? "zh-CN" : "en");

export function browserLang(): Lang {
  const list = navigator.languages && navigator.languages.length > 0 ? navigator.languages : [navigator.language];
  for (const tag of list) {
    const base = (tag || "").toLowerCase().split(/[-_]/)[0];
    if (base === "zh") return "zh";
    if (base === "en") return "en";
  }
  return "en";
}

export function loadLangPref(): LangPref {
  const v = storageGet(PREF_KEY);
  return v === "zh" || v === "en" ? v : "auto";
}

export function saveLangPref(p: LangPref): void {
  if (p === "auto") storageDel(PREF_KEY);
  else storageSet(PREF_KEY, p);
}

export const resolveLang = (pref: LangPref, browser: Lang): Lang => (pref === "auto" ? browser : pref);

export function setLang(l: Lang): void {
  cur = l;
  const tag = langTag(l);
  if (document.documentElement.lang !== tag) document.documentElement.lang = tag;
}

/** Runs before the first render so `<html lang>` and every string are right from the first paint. */
export function bootLang(): void {
  setLang(resolveLang(loadLangPref(), browserLang()));
}

/** A catalog in both languages; `en` must have exactly the keys and signatures of `zh`. */
export function defineMessages<T>(zh: T, en: NoInfer<T>): () => T {
  return () => (cur === "en" ? en : zh);
}

/** Native names of the languages, shown as themselves whatever the page language is. */
export const LANG_NAMES: Record<Lang, string> = { zh: "简体中文", en: "English" };
/** The page head's mark for each language; it sits in a fixed square, so switching moves nothing. */
export const LANG_MARKS: Record<Lang, string> = { zh: "中", en: "EN" };

let regionShort: Intl.DisplayNames | null = null;
let regionLong: Intl.DisplayNames | null = null;

/**
 * A region's name in the page language. Chinese keeps the hub's own short names; English asks the
 * browser, preferring the short form ("Hong Kong") unless that is only an abbreviation ("US").
 */
export function regionName(code: string, hubName?: string): string {
  if (cur === "zh") return hubName || code;
  try {
    regionShort ??= new Intl.DisplayNames(["en"], { type: "region", style: "short" });
    const s = regionShort.of(code);
    if (s && s.length > 3) return s;
    regionLong ??= new Intl.DisplayNames(["en"], { type: "region" });
    return regionLong.of(code) || code;
  } catch {
    return code;
  }
}

const monthFmt = new Map<string, Intl.DateTimeFormat>();

/** Month name in the page language: "short" for chart ticks, "long" for the calendar title. */
export function monthName(month: number, style: "short" | "long"): string {
  const key = `${cur}:${style}`;
  let f = monthFmt.get(key);
  if (!f) {
    f = new Intl.DateTimeFormat(langTag(), { month: style });
    monthFmt.set(key, f);
  }
  return f.format(new Date(2000, month, 1));
}

/** English plural helper: "1 day", "2 days". */
export const plural = (n: number, one: string, many: string): string => `${n} ${n === 1 ? one : many}`;

/** English ordinal: 1st, 2nd, 3rd, 11th, 21st. */
export function ordinal(n: number): string {
  const t = n % 100;
  if (t >= 11 && t <= 13) return `${n}th`;
  return `${n}${["th", "st", "nd", "rd"][n % 10] ?? "th"}`;
}
