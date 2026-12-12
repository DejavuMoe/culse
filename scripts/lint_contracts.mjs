#!/usr/bin/env node
/**
 * culse — Executable Contract Linter (zero external dependencies, Node >= 22)
 *
 * Mechanically enforces Web & C architectural invariants:
 *   CHK-WEB-01: No hardcoded colors in web/src TS/TSX outside CSS-var token readers
 *   CHK-WEB-02: Exactly two symmetric theme blocks (:root + dark); no raw colors outside :root
 *   CHK-WEB-03: WCAG 2.1 AA contrast (>= 4.5:1) for --ink/--ink-2/--ink-3/--warn on --surface & --bg
 *   CHK-WEB-04: Zero confirm/alert/prompt, zero raw <select>/<dialog>/date/checkbox, forms use noValidate
 *   CHK-WEB-05: Zero CDN scripts/WebFonts/external runtime fetch/WebSocket/EventSource
 *   CHK-WEB-06: Zero inline <script> in index.html, zero decorative gradients or neon glow
 *   CHK-WEB-07: Base 13px font, scrollbar-gutter: stable, controls >= 30px, prefers-reduced-motion
 *   CHK-C-01:   Wire Hub->Agent opcode lock (only 0x81 ACK and 0x82 PING_CONFIG >= 0x80)
 *   CHK-C-02:   Agent auth via Authorization: Bearer + User-Agent (never URL query ?token=)
 *   CHK-C-03:   Vendored C dependency SHA-256 checksums match third_party/README.md
 *   CHK-C-04:   culse.ini.example has sole [hub] section with exact 4 keys; config.c is read-only
 *   CHK-C-05:   Zero admin/alert/plaintext-token secrets persisted in src/hub/storage.c
 *   CHK-C-06:   Constant-time verification in src/hub/auth.c (no strcmp/memcmp in verify/login fns)
 *   CHK-REPO-01: Zero broken relative markdown links & zero stray temp/check directories (.culse-check-*, etc.)
 */

import fs from "node:fs";
import path from "node:path";
import crypto from "node:crypto";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const ROOT = path.resolve(__dirname, "..");

const args = new Set(process.argv.slice(2));
const onlyArg = [...args].find((a) => a.startsWith("--only="))?.slice("--only=".length) ?? "all";
const asJson = args.has("--json");

/** @type {Array<{id: string, group: "web"|"c"|"repo", ok: boolean, errors: string[]}>} */
const results = [];

function record(id, group, errors) {
  results.push({ id, group, ok: errors.length === 0, errors });
}

function readRel(rel) {
  return fs.readFileSync(path.join(ROOT, rel), "utf8");
}

function walkFiles(relDir, exts) {
  const out = [];
  const base = path.join(ROOT, relDir);
  if (!fs.existsSync(base)) return out;
  function visit(dir) {
    for (const ent of fs.readdirSync(dir, { withFileTypes: true })) {
      const full = path.join(dir, ent.name);
      if (ent.isDirectory()) {
        if (ent.name === "node_modules" || ent.name === "dist" || ent.name === ".git") continue;
        visit(full);
      } else if (exts.some((ext) => ent.name.endsWith(ext))) {
        out.push(path.relative(ROOT, full).replace(/\\/g, "/"));
      }
    }
  }
  visit(base);
  return out.sort();
}

/** Strip C/JS/CSS comments while preserving line breaks so line numbers stay exact. */
function stripComments(src, allowLineComments = true) {
  let out = "";
  let i = 0;
  let inStr = null;
  while (i < src.length) {
    const ch = src[i];
    const next = src[i + 1];
    if (inStr) {
      out += ch;
      if (ch === "\\" && i + 1 < src.length) {
        out += next;
        i += 2;
        continue;
      }
      if (ch === inStr) inStr = null;
      i++;
      continue;
    }
    if (ch === '"' || ch === "'" || ch === "`") {
      inStr = ch;
      out += ch;
      i++;
      continue;
    }
    if (ch === "/" && next === "*") {
      i += 2;
      while (i < src.length && !(src[i] === "*" && src[i + 1] === "/")) {
        if (src[i] === "\n") out += "\n";
        i++;
      }
      i += 2;
      continue;
    }
    if (allowLineComments && ch === "/" && next === "/") {
      while (i < src.length && src[i] !== "\n") i++;
      continue;
    }
    out += ch;
    i++;
  }
  return out;
}

/** Parse CSS :root blocks and return token maps + character spans of theme blocks. */
function parseCssThemeBlocks(cssClean) {
  const blocks = [];
  const re = /:root(?:\[data-theme=["']([^"']+)["']\])?\s*\{/g;
  let m;
  while ((m = re.exec(cssClean)) !== null) {
    const start = m.index;
    const bodyStart = re.lastIndex;
    let depth = 1;
    let idx = bodyStart;
    while (idx < cssClean.length && depth > 0) {
      if (cssClean[idx] === "{") depth++;
      else if (cssClean[idx] === "}") depth--;
      idx++;
    }
    const body = cssClean.slice(bodyStart, idx - 1);
    const tokens = new Map();
    for (const tm of body.matchAll(/(--[a-zA-Z0-9_-]+)\s*:\s*([^;]+);/g)) {
      tokens.set(tm[1], tm[2].trim());
    }
    blocks.push({ theme: m[1] ?? "light", start, end: idx, tokens });
  }
  return blocks;
}

function hexToRgb(hex) {
  const s = hex.trim().replace(/^#/, "");
  if (s.length === 3) {
    return [0, 1, 2].map((i) => parseInt(s[i] + s[i], 16));
  }
  if (s.length === 6) {
    return [0, 2, 4].map((i) => parseInt(s.slice(i, i + 2), 16));
  }
  return null;
}

function relLuminance([r, g, b]) {
  const lin = [r, g, b].map((c) => {
    const v = c / 255;
    return v <= 0.04045 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4);
  });
  return 0.2126 * lin[0] + 0.7152 * lin[1] + 0.0722 * lin[2];
}

function contrastRatio(hexA, hexB) {
  const a = hexToRgb(hexA);
  const b = hexToRgb(hexB);
  if (!a || !b) return null;
  const la = relLuminance(a);
  const lb = relLuminance(b);
  return (Math.max(la, lb) + 0.05) / (Math.min(la, lb) + 0.05);
}

/* ============================================================================
 * WEB CHECKS (CHK-WEB-01 .. CHK-WEB-07)
 * ========================================================================= */
function runWebChecks() {
  const webTsFiles = walkFiles("web/src", [".ts", ".tsx"]);
  const cssRaw = readRel("web/src/styles/app.css").replace(/\r\n/g, "\n");
  const cssClean = stripComments(cssRaw, false);
  const indexHtml = readRel("web/index.html");

  // CHK-WEB-01: No hardcoded colors in web/src TS/TSX outside CSS-var token readers
  {
    const errors = [];
    // Match hex literals or functional color literals with numeric args (avoids false positives on rgb( string parsers)
    const colorRe = /#(?:[0-9a-fA-F]{3,4}|[0-9a-fA-F]{6}|[0-9a-fA-F]{8})\b|\b(?:rgba?|hsla?)\s*\(\s*[\d.]/;
    for (const rel of webTsFiles) {
      const clean = stripComments(readRel(rel), true);
      const lines = clean.split(/\r?\n/);
      for (let i = 0; i < lines.length; i++) {
        const line = lines[i];
        if (!colorRe.test(line)) continue;
        // Approved exception 1: CSS custom property reader fallback, e.g. g("--ink-2", "#55524c")
        if (/\(\s*["']--[a-zA-Z0-9_-]+["']\s*,/.test(line)) continue;
        // Approved exception 2: dynamic alpha composition over CSS-var RGB triplet or parsed hex helper
        if (/rgba\(\s*\$\{/.test(line)) continue;
        errors.push(`${rel}:${i + 1}: hardcoded color literal outside CSS token reader -> ${line.trim()}`);
      }
    }
    record("CHK-WEB-01", "web", errors);
  }

  // CHK-WEB-02: Exactly 2 symmetric theme blocks; zero raw colors in app.css outside :root
  {
    const errors = [];
    const blocks = parseCssThemeBlocks(cssClean);
    const themes = blocks.map((b) => b.theme);
    if (blocks.length !== 2 || !themes.includes("light") || !themes.includes("dark")) {
      errors.push(`web/src/styles/app.css: expected exactly 2 :root theme blocks (light + dark), found [${themes.join(", ")}]`);
    } else {
      const lightBlock = blocks.find((b) => b.theme === "light");
      const darkBlock = blocks.find((b) => b.theme === "dark");
      for (const tok of darkBlock.tokens.keys()) {
        if (!lightBlock.tokens.has(tok)) {
          errors.push(`web/src/styles/app.css: dark theme token ${tok} missing from light :root`);
        }
      }
    }
    // Check lines outside :root blocks for raw color literals (cssClean is LF-normalized)
    const colorRe = /#(?:[0-9a-fA-F]{3,4}|[0-9a-fA-F]{6}|[0-9a-fA-F]{8})\b|\brgba?\s*\(|\bhsla?\s*\(/;
    const lines = cssClean.split("\n");
    let offset = 0;
    for (let i = 0; i < lines.length; i++) {
      const line = lines[i];
      const lineStart = offset;
      const lineEnd = offset + line.length;
      offset = lineEnd + 1;
      const insideRoot = blocks.some((b) => lineStart >= b.start && lineEnd <= b.end);
      if (insideRoot) continue;
      if (!colorRe.test(line)) continue;
      // Alpha mask gradients (mask-image: linear-gradient(..., transparent, #000 ...)) are alpha masks, not rendered colors
      if (/mask-image\s*:/.test(line)) continue;
      errors.push(`web/src/styles/app.css:${i + 1}: raw color outside :root theme tokens -> ${line.trim()}`);
    }
    record("CHK-WEB-02", "web", errors);
  }

  // CHK-WEB-03: WCAG 2.1 AA contrast math on :root light & dark tokens
  {
    const errors = [];
    const blocks = parseCssThemeBlocks(cssClean);
    for (const block of blocks) {
      const bg = block.tokens.get("--bg");
      const surface = block.tokens.get("--surface");
      if (!bg || !surface) {
        errors.push(`app.css [${block.theme}]: missing --bg or --surface token`);
        continue;
      }
      const checks = [
        ["--ink", surface, 7.0, "AAA primary on card"],
        ["--ink-2", surface, 4.5, "AA secondary on card"],
        ["--ink-2", bg, 4.5, "AA secondary on bg"],
        ["--ink-3", surface, 4.5, "AA muted text on card"],
        ["--ink-3", bg, 4.5, "AA muted text on bg"],
        ["--warn", surface, 4.5, "AA warn text on card"],
        ["--warn", bg, 4.5, "AA warn text on bg"],
      ];
      for (const [fgName, bgHex, minRatio, label] of checks) {
        const fgHex = block.tokens.get(fgName);
        if (!fgHex) {
          errors.push(`app.css [${block.theme}]: missing ${fgName}`);
          continue;
        }
        const ratio = contrastRatio(fgHex, bgHex);
        if (ratio === null) {
          errors.push(`app.css [${block.theme}]: non-hex token ${fgName}=${fgHex}`);
        } else if (ratio < minRatio) {
          errors.push(
            `app.css [${block.theme}]: ${fgName} (${fgHex}) on ${bgHex} = ${ratio.toFixed(2)}:1 < ${minRatio.toFixed(1)}:1 (${label})`
          );
        }
      }
    }
    record("CHK-WEB-03", "web", errors);
  }

  // CHK-WEB-04: Zero confirm/alert/prompt, zero raw native controls, all <form> use noValidate
  {
    const errors = [];
    const dialogCallRe = /\b(?:window\.)?(?:confirm|alert|prompt)\s*\(/;
    const nativeCtrlRe = /<select\b|<dialog\b|type\s*=\s*["'](?:date|datetime-local|checkbox)["']/;
    for (const rel of webTsFiles) {
      const clean = stripComments(readRel(rel), true);
      const lines = clean.split(/\r?\n/);
      const isUiPrimitives = rel === "web/src/components/ui.tsx";
      for (let i = 0; i < lines.length; i++) {
        const line = lines[i];
        if (dialogCallRe.test(line)) {
          errors.push(`${rel}:${i + 1}: forbidden browser dialog call -> ${line.trim()}`);
        }
        if (!isUiPrimitives && nativeCtrlRe.test(line)) {
          errors.push(`${rel}:${i + 1}: forbidden native form/dialog control outside ui.tsx -> ${line.trim()}`);
        }
      }
      for (const fm of clean.matchAll(/<form\b([^>]*)>/gs)) {
        if (!/\bnoValidate\b/.test(fm[1])) {
          const lineNo = clean.slice(0, fm.index).split(/\r?\n/).length;
          errors.push(`${rel}:${lineNo}: <form> missing noValidate (triggers browser validation bubble)`);
        }
      }
    }
    record("CHK-WEB-04", "web", errors);
  }

  // CHK-WEB-05: Zero CDN scripts, WebFonts, or external runtime fetch/WebSocket/EventSource
  {
    const errors = [];
    if (/@font-face\b/i.test(cssClean)) {
      errors.push("web/src/styles/app.css: forbidden @font-face (system font stacks only)");
    }
    if (/url\(\s*['"]?https?:\/\//i.test(cssClean)) {
      errors.push("web/src/styles/app.css: forbidden external url(http...)");
    }
    const cdnRe = /<(?:script|link)\b[^>]*\b(?:src|href)\s*=\s*["']https?:\/\/|fonts\.googleapis\.com|cdnjs\.cloudflare|cdn\.jsdelivr|unpkg\.com/i;
    if (cdnRe.test(indexHtml)) {
      errors.push("web/index.html: forbidden external CDN script/stylesheet/font reference");
    }
    const extRuntimeRe = /\b(?:fetch|new\s+WebSocket|new\s+EventSource)\s*\(\s*["'`]?(?:https?|wss?):\/\//i;
    for (const rel of webTsFiles) {
      const clean = stripComments(readRel(rel), true);
      const lines = clean.split(/\r?\n/);
      for (let i = 0; i < lines.length; i++) {
        if (cdnRe.test(lines[i])) {
          errors.push(`${rel}:${i + 1}: forbidden CDN reference -> ${lines[i].trim()}`);
        }
        if (extRuntimeRe.test(lines[i])) {
          errors.push(`${rel}:${i + 1}: forbidden external runtime network call -> ${lines[i].trim()}`);
        }
      }
    }
    record("CHK-WEB-05", "web", errors);
  }

  // CHK-WEB-06: Zero inline <script> body in index.html; zero decorative gradients or neon glow
  {
    const errors = [];
    const lowerHtml = indexHtml.toLowerCase();
    let searchPos = 0;
    while (true) {
      const openIdx = lowerHtml.indexOf("<script", searchPos);
      if (openIdx < 0) break;
      const nextCh = lowerHtml[openIdx + 7];
      if (nextCh && !/[\s/>]/.test(nextCh)) {
        searchPos = openIdx + 7;
        continue;
      }
      const openEnd = lowerHtml.indexOf(">", openIdx + 7);
      if (openEnd < 0) {
        errors.push("web/index.html: unclosed <script> opening tag");
        break;
      }
      if (lowerHtml[openEnd - 1] === "/") {
        searchPos = openEnd + 1;
        continue;
      }
      const closeIdx = lowerHtml.indexOf("</script", openEnd + 1);
      if (closeIdx < 0) {
        errors.push("web/index.html: unclosed <script> element");
        break;
      }
      if (indexHtml.slice(openEnd + 1, closeIdx).trim().length > 0) {
        errors.push("web/index.html: forbidden inline <script> body (CSP script-src 'self')");
      }
      const closeEnd = lowerHtml.indexOf(">", closeIdx + 8);
      searchPos = closeEnd >= 0 ? closeEnd + 1 : closeIdx + 8;
    }
    const lines = cssClean.split(/\r?\n/);
    for (let i = 0; i < lines.length; i++) {
      const line = lines[i];
      if (/(?:linear|radial|conic)-gradient\s*\(/i.test(line) && !/mask-image\s*:/i.test(line)) {
        // Allow solid 1px hairline rules drawn as linear-gradient(var(--line), var(--line))
        if (!/linear-gradient\(\s*var\(--line\)\s*,\s*var\(--line\)\s*\)/.test(line)) {
          errors.push(`web/src/styles/app.css:${i + 1}: forbidden decorative CSS gradient -> ${line.trim()}`);
        }
      }
      // Neon glow check: box-shadow layer with non-zero blur (> 0px) using a semantic accent color var
      if (/box-shadow\s*:/.test(line)) {
        const valMatch = line.match(/box-shadow\s*:\s*([^;}]+)/);
        if (valMatch) {
          // Split shadow layers on commas outside parentheses
          const layers = [];
          let cur = "";
          let depth = 0;
          for (const ch of valMatch[1]) {
            if (ch === "(") depth++;
            else if (ch === ")") depth--;
            if (ch === "," && depth === 0) {
              layers.push(cur.trim());
              cur = "";
            } else {
              cur += ch;
            }
          }
          if (cur.trim()) layers.push(cur.trim());
          for (const layer of layers) {
            const cleanLayer = layer.replace(/\binset\b/g, "").trim();
            // Syntax: <offset-x> <offset-y> [blur-radius] [spread-radius] <color>
            const nums = cleanLayer.match(/^(-?\d+(?:\.\d+)?(?:px)?)\s+(-?\d+(?:\.\d+)?(?:px)?)\s+(\d+(?:\.\d+)?)px\b/);
            if (nums && parseFloat(nums[3]) > 0 && /var\(--(?:ok|warn|err|rx|tx)\)/.test(cleanLayer)) {
              errors.push(`web/src/styles/app.css:${i + 1}: forbidden colored neon-glow box-shadow -> ${line.trim()}`);
            }
          }
        }
      }
    }
    record("CHK-WEB-06", "web", errors);
  }

  // CHK-WEB-07: Base 13px font, scrollbar-gutter: stable, controls >= 30px, prefers-reduced-motion
  {
    const errors = [];
    if (!/body\s*\{[^}]*font\s*:[^;]*\b13px\b/s.test(cssClean) && !/body\s*\{[^}]*font-size\s*:\s*13px\b/s.test(cssClean)) {
      errors.push("web/src/styles/app.css: body must declare 13px base font size");
    }
    if (!/html\s*\{[^}]*scrollbar-gutter\s*:\s*stable\b/s.test(cssClean)) {
      errors.push("web/src/styles/app.css: html must declare scrollbar-gutter: stable");
    }
    for (const sel of [".btn", ".input"]) {
      const re = new RegExp(`\\${sel}\\s*\\{[^}]*\\bheight\\s*:\\s*(\\d+(?:\\.\\d+)?)px`, "s");
      const m = cssClean.match(re);
      if (!m || Number(m[1]) < 30) {
        errors.push(`web/src/styles/app.css: ${sel} default height must be >= 30px (got ${m ? m[1] + "px" : "missing"})`);
      }
    }
    if (!/@media\s*\(\s*prefers-reduced-motion\s*:\s*reduce\s*\)/.test(cssClean)) {
      errors.push("web/src/styles/app.css: missing @media (prefers-reduced-motion: reduce)");
    }
    record("CHK-WEB-07", "web", errors);
  }
}

/* ============================================================================
 * C / BACKEND CHECKS (CHK-C-01 .. CHK-C-06)
 * ========================================================================= */
function runCChecks() {
  // CHK-C-01: Wire protocol Hub->Agent opcode lock in include/culse/wire.h
  {
    const errors = [];
    const wire = stripComments(readRel("include/culse/wire.h"), true);
    const enumMatch = wire.match(/typedef\s+enum\s*\{([\s\S]*?)\}\s*culse_msg_type_t\s*;/);
    if (!enumMatch) {
      errors.push("include/culse/wire.h: could not locate culse_msg_type_t enum");
    } else {
      const hubToAgent = [];
      for (const em of enumMatch[1].matchAll(/\b(CULSE_MSG_[A-Z0-9_]+)\s*=\s*(0x[0-9a-fA-F]+|\d+)/g)) {
        const name = em[1];
        const val = Number(em[2]);
        if (val >= 0x80) hubToAgent.push(`${name}=0x${val.toString(16)}`);
      }
      const allowed = ["CULSE_MSG_ACK=0x81", "CULSE_MSG_PING_CONFIG=0x82"];
      if (hubToAgent.length !== allowed.length || !allowed.every((a) => hubToAgent.includes(a))) {
        errors.push(
          `include/culse/wire.h: Hub->Agent opcodes (>= 0x80) must be strictly [${allowed.join(", ")}], found [${hubToAgent.join(", ")}]`
        );
      }
    }
    record("CHK-C-01", "c", errors);
  }

  // CHK-C-02: Agent auth via Authorization: Bearer + User-Agent (never URL query ?token=)
  {
    const errors = [];
    const agentFiles = walkFiles("src/agent", [".c"]);
    let sawBearer = false;
    let sawUserAgent = false;
    for (const rel of agentFiles) {
      const clean = stripComments(readRel(rel), true);
      if (/Authorization:\s*Bearer\b/.test(clean)) sawBearer = true;
      if (/User-Agent:\s*%s|User-Agent:\s*culse\//.test(clean)) sawUserAgent = true;
      const lines = clean.split(/\r?\n/);
      for (let i = 0; i < lines.length; i++) {
        if (/[?&]token\s*=/.test(lines[i])) {
          errors.push(`${rel}:${i + 1}: forbidden URL query token parameter -> ${lines[i].trim()}`);
        }
      }
    }
    if (!sawBearer) errors.push("src/agent/*.c: missing Authorization: Bearer header");
    if (!sawUserAgent) errors.push("src/agent/*.c: missing User-Agent header");
    record("CHK-C-02", "c", errors);
  }

  // CHK-C-03: Vendored C dependency SHA-256 checksums match third_party/README.md
  {
    const errors = [];
    const readme = readRel("third_party/README.md");
    const expectedFiles = [
      ["yyjson.h", "third_party/yyjson/yyjson.h"],
      ["yyjson.c", "third_party/yyjson/yyjson.c"],
      ["monocypher.h", "third_party/monocypher/monocypher.h"],
      ["monocypher.c", "third_party/monocypher/monocypher.c"],
    ];
    for (const [name, rel] of expectedFiles) {
      const re = new RegExp(`\`${name.replace(".", "\\.")}\`:\\s*\`([0-9A-Fa-f]{64})\``);
      const m = readme.match(re);
      if (!m) {
        errors.push(`third_party/README.md: missing SHA-256 entry for ${name}`);
        continue;
      }
      const actual = crypto.createHash("sha256").update(fs.readFileSync(path.join(ROOT, rel))).digest("hex").toUpperCase();
      if (actual !== m[1].toUpperCase()) {
        errors.push(`${rel}: SHA-256 mismatch (expected ${m[1].toUpperCase()}, got ${actual})`);
      }
    }
    record("CHK-C-03", "c", errors);
  }

  // CHK-C-04: culse.ini.example has sole [hub] section + exact 4 keys; config.c is read-only
  {
    const errors = [];
    const iniLines = readRel("packaging/culse.ini.example").split(/\r?\n/);
    const sections = [];
    const keys = [];
    for (const raw of iniLines) {
      const line = raw.trim();
      if (!line || line.startsWith("#") || line.startsWith(";")) continue;
      const sm = line.match(/^\[([^\]]+)\]$/);
      if (sm) {
        sections.push(sm[1].trim());
        continue;
      }
      const km = line.match(/^([A-Za-z0-9_.-]+)\s*=/);
      if (km) keys.push(km[1].trim());
    }
    const wantKeys = ["listen_addr", "listen_port", "sqlite_path", "secrets_file"];
    if (sections.length !== 1 || sections[0] !== "hub") {
      errors.push(`packaging/culse.ini.example: expected sole [hub] section, found [${sections.join(", ")}]`);
    }
    if (keys.length !== wantKeys.length || !wantKeys.every((k) => keys.includes(k))) {
      errors.push(`packaging/culse.ini.example: expected exact 4 keys [${wantKeys.join(", ")}], found [${keys.join(", ")}]`);
    }
    const cfgSrc = stripComments(readRel("src/common/config.c"), true);
    if (/fopen\s*\([^,]+,\s*"[^"]*[wa+]|\bopen\s*\([^)]*(?:O_WRONLY|O_RDWR|O_CREAT)|\bcreat\s*\(/.test(cfgSrc)) {
      errors.push("src/common/config.c: culse.ini loader must never open files for writing");
    }
    record("CHK-C-04", "c", errors);
  }

  // CHK-C-05: Zero admin/alert/plaintext-token secrets persisted in src/hub/storage.c
  {
    const errors = [];
    const storageSrc = stripComments(readRel("src/hub/storage.c"), true);
    const forbidden = ["admin_pw_hash", "admin_password_hash", "admin_user", "telegram_bot_token", "webhook_secret"];
    const lines = storageSrc.split(/\r?\n/);
    for (let i = 0; i < lines.length; i++) {
      for (const word of forbidden) {
        if (new RegExp(`\\b${word}\\b`).test(lines[i])) {
          errors.push(`src/hub/storage.c:${i + 1}: forbidden secret identifier '${word}' in SQLite storage layer`);
        }
      }
      // Only hashed token_hash is allowed, never a plaintext node_token column
      if (/\bnode_token\b/.test(lines[i])) {
        errors.push(`src/hub/storage.c:${i + 1}: forbidden plaintext 'node_token' reference in storage.c`);
      }
    }
    record("CHK-C-05", "c", errors);
  }

  // CHK-C-06: Constant-time credential verification in src/hub/auth.c
  {
    const errors = [];
    const authSrc = stripComments(readRel("src/hub/auth.c"), true);
    const fns = [
      { name: "culse_auth_login", mustCall: ["culse_consttime_eq32", "culse_password_verify"] },
      { name: "culse_auth_verify_password", mustCall: ["culse_password_verify"] },
      { name: "culse_auth_verify_session", mustCall: ["culse_consttime_eq32"] },
      { name: "culse_auth_verify_node_token", mustCall: ["culse_consttime_eq32"] },
    ];
    for (const fn of fns) {
      const startRe = new RegExp(`\\b${fn.name}\\s*\\([^)]*\\)\\s*\\{`);
      const m = startRe.exec(authSrc);
      if (!m) {
        errors.push(`src/hub/auth.c: missing function ${fn.name}`);
        continue;
      }
      let depth = 1;
      let idx = m.index + m[0].length;
      while (idx < authSrc.length && depth > 0) {
        if (authSrc[idx] === "{") depth++;
        else if (authSrc[idx] === "}") depth--;
        idx++;
      }
      const body = authSrc.slice(m.index + m[0].length, idx - 1);
      for (const req of fn.mustCall) {
        if (!new RegExp(`\\b${req}\\s*\\(`).test(body)) {
          errors.push(`src/hub/auth.c:${fn.name}: must call ${req}()`);
        }
      }
      if (/\b(?:strcmp|strncmp|memcmp)\s*\(/.test(body)) {
        errors.push(`src/hub/auth.c:${fn.name}: non-constant-time strcmp/strncmp/memcmp forbidden in auth verification`);
      }
    }
    record("CHK-C-06", "c", errors);
  }
}

/* ============================================================================
 * REPO HYGIENE CHECKS (CHK-REPO-01)
 * ========================================================================= */
function runRepoChecks() {
  const errors = [];

  // (a) Verify zero broken relative markdown links across all repo .md files
  const mdFiles = walkFiles(".", [".md"]);
  for (const rel of mdFiles) {
    const src = readRel(rel);
    const dir = path.dirname(path.join(ROOT, rel));
    const lines = src.split(/\r?\n/);
    let inFence = false;
    for (let i = 0; i < lines.length; i++) {
      const line = lines[i];
      if (/^\s*```/.test(line)) {
        inFence = !inFence;
        continue;
      }
      if (inFence) continue;
      // Strip inline code spans so example markdown in backticks is ignored
      const noCode = line.replace(/`[^`]*`/g, "");
      for (const m of noCode.matchAll(/!?\[[^\]]*\]\(([^)\s]+)(?:\s+"[^"]*")?\)/g)) {
        const rawTarget = m[1].trim();
        if (
          !rawTarget ||
          rawTarget.startsWith("#") ||
          /^(?:https?|mailto|data):/i.test(rawTarget)
        ) {
          continue;
        }
        const targetNoHash = rawTarget.split("#")[0].split("?")[0];
        if (!targetNoHash) continue;
        const resolved = path.resolve(dir, targetNoHash);
        if (!fs.existsSync(resolved)) {
          errors.push(`${rel}:${i + 1}: broken relative markdown link -> (${rawTarget})`);
        }
      }
    }
  }

  // (b) Verify zero stray temp/check artifacts (.culse-check-*, *.tmp, *.bak, *.orig) in repo tree
  const strayDirRe = /^\.culse-check-/;
  const strayFileRe = /\.(?:tmp|bak|orig)$|^\.culse-check-/;
  function scanStray(dir) {
    for (const ent of fs.readdirSync(dir, { withFileTypes: true })) {
      const name = ent.name;
      if (name === ".git" || name === "node_modules" || name === "build" || name === "dist") continue;
      const full = path.join(dir, name);
      const rel = path.relative(ROOT, full).replace(/\\/g, "/");
      if (ent.isDirectory()) {
        if (strayDirRe.test(name)) {
          errors.push(`${rel}: forbidden stray check/temp directory in repository`);
          continue;
        }
        scanStray(full);
      } else if (ent.isFile() && strayFileRe.test(name)) {
        errors.push(`${rel}: forbidden stray temp/backup artifact in repository`);
      }
    }
  }
  scanStray(ROOT);

  record("CHK-REPO-01", "repo", errors);
}

if (onlyArg === "all" || onlyArg === "web") runWebChecks();
if (onlyArg === "all" || onlyArg === "c") runCChecks();
if (onlyArg === "all" || onlyArg === "repo") runRepoChecks();

const failed = results.filter((r) => !r.ok);
if (asJson) {
  console.log(JSON.stringify({ ok: failed.length === 0, passed: results.length - failed.length, total: results.length, results }, null, 2));
} else {
  for (const r of results) {
    console.log(`${r.ok ? "PASS" : "FAIL"} ${r.id}`);
    for (const e of r.errors) console.log(`  - ${e}`);
  }
  console.log(`\nSummary: ${results.length - failed.length}/${results.length} contract checks passed.`);
}
process.exit(failed.length === 0 ? 0 : 1);
