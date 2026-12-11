import type { BillCycle, BillingMode, SiteTheme } from "../types";
import { defineMessages, ordinal, plural } from "./index";

/** Strings of the shell, the board-wide vocabulary, number formats and the shared controls. */
export const common = defineMessages({
  nav: { board: "概览", nodes: "节点", alerts: "告警", settings: "设置" },
  navLabel: "管理",
  mode: { auto: "跟随系统", light: "浅色", dark: "深色" } as Record<SiteTheme, string>,
  themeTip: (mode: string) => `配色：${mode}`,
  themeAria: (mode: string) => `配色：${mode}，点击切换`,
  langLabel: "语言",
  langAuto: "跟随浏览器",
  signIn: "登录",
  signOut: "退出",
  hubConnecting: "正在连接 Hub",
  hubDown: "无法连接到 Hub，正在重试",
  retry: "重试",
  retryNow: "立即重试",
  lagging: "连接中断，正在重连",
  chunkDetail: "详情界面加载失败",
  chunkLogin: "登录界面加载失败",
  chunkAdmin: "管理界面加载失败",
  nodeMissing: "找不到这个节点",

  online: "在线",
  offline: "离线",
  timeout: "超时",
  free: "免费",
  noExpiry: "长期",
  disk: "硬盘",
  load: "负载",
  cores: (n: number) => `${n} 核`,
  billMode: { both: "上传 + 下载", max: "取较大值", outbound: "仅上传" } as Record<BillingMode, string>,

  fmt: {
    uptimeLong: (d: number, h: number, m: number) => (d > 0 ? `${d} 天 ${h} 时` : `${h} 时 ${m} 分`),
    uptimeShort: (d: number, h: number, m: number) => (d > 0 ? `${d} 天` : h > 0 ? `${h} 小时` : `${m} 分钟`),
    cycle: { month: "月", quarter: "季", halfyear: "半年", year: "年", "2year": "两年", "3year": "三年", once: "一次性" } as Record<BillCycle, string>,
    priceOnce: (money: string) => `${money} 一次性`,
    pricePer: (money: string, per: string) => `${money} / ${per}`,
    daysLeft: (days: number) => (days < 0 ? `已过期 ${-days} 天` : days === 0 ? "今天到期" : `剩 ${days} 天`),
    resetDay: (day: number) => `每月 ${day} 日重置`
  },

  login: {
    title: "登录",
    username: "用户名",
    password: "密码",
    missing: "填写用户名和密码",
    done: "已登录"
  },

  /** Hub error codes and browser failures, as the admin reads them. */
  errors: {
    "HTTP 401": "登录已过期，请重新登录",
    auth_required: "登录已过期，请重新登录",
    forbidden: "没有权限",
    rate_limited: "尝试次数过多，请稍后再试",
    bad_json: "请求格式不正确",
    bad_node_id: "节点 ID 只能包含字母、数字和 -",
    id_taken: "节点 ID 已被占用",
    id_failed: "Hub 没能生成节点 ID",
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
  } as Record<string, string>
}, {
  nav: { board: "Overview", nodes: "Nodes", alerts: "Alerts", settings: "Settings" },
  navLabel: "Admin",
  mode: { auto: "System", light: "Light", dark: "Dark" },
  themeTip: (mode) => `Theme: ${mode}`,
  themeAria: (mode) => `Theme: ${mode}, click to change`,
  langLabel: "Language",
  langAuto: "Browser default",
  signIn: "Sign in",
  signOut: "Sign out",
  hubConnecting: "Connecting to the hub",
  hubDown: "Cannot reach the hub, retrying",
  retry: "Retry",
  retryNow: "Retry now",
  lagging: "Connection lost, reconnecting",
  chunkDetail: "The detail view failed to load",
  chunkLogin: "The sign-in view failed to load",
  chunkAdmin: "The admin view failed to load",
  nodeMissing: "Node not found",

  online: "Online",
  offline: "Offline",
  timeout: "timeout",
  free: "Free",
  noExpiry: "No expiry",
  disk: "Disk",
  load: "Load",
  cores: (n) => plural(n, "core", "cores"),
  billMode: { both: "Up + down", max: "Larger side", outbound: "Upload only" },

  fmt: {
    uptimeLong: (d, h, m) => (d > 0 ? `${d}d ${h}h` : `${h}h ${m}m`),
    uptimeShort: (d, h, m) => (d > 0 ? plural(d, "day", "days") : h > 0 ? plural(h, "hour", "hours") : `${m} min`),
    cycle: { month: "mo", quarter: "qtr", halfyear: "6 mo", year: "yr", "2year": "2 yr", "3year": "3 yr", once: "one-time" },
    priceOnce: (money) => `${money} one-time`,
    pricePer: (money, per) => `${money} / ${per}`,
    daysLeft: (days) => (days < 0 ? `Expired ${plural(-days, "day", "days")} ago` : days === 0 ? "Expires today" : `${plural(days, "day", "days")} left`),
    resetDay: (day) => `Resets on the ${ordinal(day)}`
  },

  login: {
    title: "Sign in",
    username: "Username",
    password: "Password",
    missing: "Enter your username and password",
    done: "Signed in"
  },

  errors: {
    "HTTP 401": "Session expired, sign in again",
    auth_required: "Session expired, sign in again",
    forbidden: "Not allowed",
    rate_limited: "Too many attempts, try again later",
    bad_json: "Malformed request",
    bad_node_id: "A node ID may only contain letters, digits and -",
    id_taken: "That node ID is already taken",
    id_failed: "The hub could not create a node ID",
    invalid_node: "No such node",
    invalid_traffic: "Invalid traffic figures",
    invalid_priority: "Priority must be a whole number from -9999 to 9999",
    save_failed: "The hub could not write to its database",
    token_failed: "The hub could not create a token",
    bad_range: "Unsupported time range",
    invalid_credentials: "Wrong username or password",
    invalid_password: "The password does not meet the requirements",
    invalid_url: "Invalid link, use a direct http or https URL",
    https_unsupported: "This hub was built without TLS, use an http link",
    download_running: "A download is already running",
    download_start_failed: "Could not start the download",
    invalid_username: "A username may only contain letters, digits and . _ -",
    missing_targets: "Nothing to save",
    not_found: "Not found",
    "Failed to fetch": "Cannot reach the hub"
  }
});
