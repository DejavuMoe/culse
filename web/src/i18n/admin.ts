import type { BillCycle } from "../types";
import { defineMessages, monthName } from "./index";

/** The back office: node editor, install step, node list, alerts, settings and their controls. */
export const admin = defineMessages({
  cycles: { month: "月付", quarter: "季付", halfyear: "半年付", year: "年付", "2year": "两年付", "3year": "三年付", once: "一次性" } as Record<BillCycle, string>,
  visPublic: "公开",
  visHidden: "隐藏",
  backToNodes: "返回节点列表",

  editor: {
    addNode: "添加节点",
    viewDetail: "详情",
    basic: "基本",
    billing: "账单",
    traffic: "流量",
    nodeId: "节点 ID",
    nodeIdHint: "创建后不可修改",
    nodeIdAuto: "留空自动生成",
    name: "名称",
    priority: "优先级",
    priorityHint: "越大越靠前",
    visibility: "可见性",
    publicNote: "公开备注",
    privateNote: "私有备注",
    price: "价格",
    currency: "币种",
    cycle: "付款周期",
    expires: "到期日",
    autoRenew: "到期后自动顺延",
    quota: "每期额度",
    unit: "单位",
    unlimited: "不限",
    resetDay: "每月重置日",
    mode: "计算方式",
    fix: "流量校正",
    fixTx: "本期上传",
    fixRx: "本期下载",
    fixTotalTx: "累计上传",
    fixTotalRx: "累计下载",
    write: "写入",
    written: "已写入",
    deleteNode: "删除节点",
    confirmDelete: "确认删除",
    deleteHint: "Token 立即失效，历史和流量记录一并清除",
    agent: "Agent",
    token: "Token",
    reissue: "重新签发 Token",
    confirmReissue: "确认签发",
    reissueHint: "Agent 立即断开，旧 Token 失效",
    errId: "节点 ID 只能用字母、数字和 -",
    errPrice: "价格填不小于 0 的数字",
    errDate: "到期日格式不正确（YYYY-MM-DD）",
    errQuota: "每期额度填 0 到 1048576 GiB",
    errResetDay: "重置日填 1 到 28",
    errFixAll: "四项都填不小于 0 的数字",
    errFixTotal: "累计不能小于本期"
  },

  install: {
    title: (node: string) => `在 ${node} 上安装 Agent`,
    system: "系统",
    command: "命令",
    once: "Token 只在这一页显示。",
    done: "完成"
  },

  nodes: {
    empty: "还没有节点",
    neverConnected: "未连接过"
  },

  targets: {
    title: "TCPing 目标",
    name: "名称",
    host: "主机",
    port: "端口",
    interval: "间隔",
    intervalLabel: "间隔（秒）",
    sec: "秒",
    secN: (n: number) => `${n} 秒`,
    namePh: "电信",
    errHost: "填写主机",
    errPort: "端口填 1 到 65535",
    errInterval: "间隔不少于 5 秒"
  },

  alerts: {
    sec: "秒",
    notify: "通知",
    unchanged: "不修改",
    optional: "可选",
    thresholds: "阈值",
    offlineAfter: "离线判定",
    trafficAlert: "流量告警",
    expiryAlert: "到期提醒",
    days: "天",
    sendTest: "发送测试",
    sent: "已发送",
    /** A failed test's error code in words; null for a code that is not about a test. */
    testError: (code: string): string | null => {
      const hit = /^(telegram|webhook)_http_(\d+)$/.exec(code);
      if (hit) {
        const n = Number(hit[2]);
        if (hit[1] === "telegram") {
          if (n === 401 || n === 404) return "Telegram 拒绝了这个 Token";
          if (n === 400) return "Telegram 拒绝了这个 Chat ID";
          if (n === 403) return "这个 Bot 无权向该会话发消息";
          if (n === 429) return "Telegram 限制了请求频率，稍后再试";
          return `Telegram 返回 HTTP ${n}`;
        }
        if (n === 401 || n === 403) return "Webhook 拒绝了这次请求";
        if (n === 404) return "Webhook 地址不存在";
        return `Webhook 返回 HTTP ${n}`;
      }
      if (code === "telegram_failed") return "连不上 Telegram";
      if (code === "webhook_failed") return "连不上 Webhook";
      return null;
    },
    errOffline: "离线判定填 0 到 86400 的整数",
    errTraffic: "流量告警填 0 到 100 的整数",
    errExpiry: "到期提醒填 0 到 365 的整数"
  },

  settings: {
    site: "站点",
    siteTitle: "标题",
    defaultTheme: "默认配色",
    globe: "首页地球",
    globeOpen: "展开",
    globeShut: "收起",
    region: "地区识别",
    fromUrl: "从直链下载",
    mmdbUrl: "MMDB 直链",
    download: "下载",
    started: "已开始",
    loaded: "已加载",
    notLoaded: "未加载",
    dlFailed: (reason: string) => `下载失败：${reason}`,
    unknownReason: "未知原因",
    admin: "管理员",
    username: "用户名",
    newPassword: "新密码",
    currentPassword: "当前密码",
    currentHint: "修改时必填",
    currentRequired: "必填",
    currentWrong: "不正确",
    data: "数据",
    dataDir: "数据目录",
    database: "数据库",
    backup: "下载备份",
    errUsername: "用户名只能用字母、数字和 . _ -",
    errUrl: "填写 http 或 https 开头的直链",
    dlErrors: {
      connect_failed: "连接不上",
      tls_failed: "证书校验没有通过",
      https_unsupported: "这个 Hub 没有编译 TLS",
      send_failed: "传输中断",
      read_failed: "传输中断",
      timeout: "超时",
      bad_response: "响应无法解析",
      bad_redirect: "跳转地址无效",
      insecure_redirect: "拒绝从 https 跳到 http",
      too_many_redirects: "跳转次数过多",
      too_large: "文件过大",
      truncated: "文件不完整",
      not_mmdb: "不是 MMDB 文件",
      write_failed: "写不进数据目录",
      cancelled: "已取消",
      out_of_memory: "内存不足",
      invalid_url: "链接无效"
    } as Record<string, string>
  },

  unsaved: "有未保存的修改",
  discard: "放弃",
  add: "添加",
  added: "已添加",
  save: "保存",
  saved: "已保存",
  cancel: "取消",
  remove: "移除",
  confirm: "确认",

  cal: {
    week: ["一", "二", "三", "四", "五", "六", "日"],
    title: (y: number, m: number) => `${y} 年 ${m + 1} 月`,
    open: "打开日历",
    prevYear: "上一年",
    prevMonth: "上个月",
    nextMonth: "下个月",
    nextYear: "下一年",
    clear: "清除",
    today: "今天"
  },

  copy: {
    copy: "复制",
    copyWhat: (what: string) => `复制 ${what}`,
    copied: "已复制",
    selected: "已选中",
    selectedHint: "已选中，请手动复制"
  }
}, {
  cycles: { month: "Monthly", quarter: "Quarterly", halfyear: "Semiannually", year: "Annually", "2year": "Biennially", "3year": "Triennially", once: "One-time" },
  visPublic: "Public",
  visHidden: "Hidden",
  backToNodes: "Back to nodes",

  editor: {
    addNode: "Add node",
    viewDetail: "Details",
    basic: "Basics",
    billing: "Billing",
    traffic: "Traffic",
    nodeId: "Node ID",
    nodeIdHint: "permanent",
    nodeIdAuto: "Blank to generate",
    name: "Name",
    priority: "Priority",
    priorityHint: "higher first",
    visibility: "Visibility",
    publicNote: "Public note",
    privateNote: "Private note",
    price: "Price",
    currency: "Currency",
    cycle: "Billing cycle",
    expires: "Expires",
    autoRenew: "Auto-renew",
    quota: "Quota per cycle",
    unit: "Unit",
    unlimited: "Unlimited",
    resetDay: "Monthly reset day",
    mode: "Counted as",
    fix: "Correct traffic",
    fixTx: "Upload this cycle",
    fixRx: "Download this cycle",
    fixTotalTx: "Total upload",
    fixTotalRx: "Total download",
    write: "Write",
    written: "Written",
    deleteNode: "Delete node",
    confirmDelete: "Confirm delete",
    deleteHint: "The token stops working at once, history and traffic records are erased",
    agent: "Agent",
    token: "Token",
    reissue: "Reissue token",
    confirmReissue: "Confirm reissue",
    reissueHint: "The agent disconnects at once, the old token stops working",
    errId: "A node ID may only use letters, digits and -",
    errPrice: "Price must be a number of 0 or more",
    errDate: "Expiry date must be YYYY-MM-DD",
    errQuota: "Quota must be 0 to 1048576 GiB",
    errResetDay: "Reset day must be 1 to 28",
    errFixAll: "All four must be numbers of 0 or more",
    errFixTotal: "A total cannot be less than this cycle"
  },

  install: {
    title: (node) => `Install the agent on ${node}`,
    system: "System",
    command: "Command",
    once: "The token is shown on this page only.",
    done: "Done"
  },

  nodes: {
    empty: "No nodes yet",
    neverConnected: "Never connected"
  },

  targets: {
    title: "TCPing targets",
    name: "Name",
    host: "Host",
    port: "Port",
    interval: "Interval",
    intervalLabel: "Interval (seconds)",
    sec: "s",
    secN: (n) => `${n} s`,
    namePh: "Telecom",
    errHost: "Enter a host",
    errPort: "Port must be 1 to 65535",
    errInterval: "Interval must be at least 5 seconds"
  },

  alerts: {
    sec: "s",
    notify: "Notifications",
    unchanged: "Unchanged",
    optional: "Optional",
    thresholds: "Thresholds",
    offlineAfter: "Offline after",
    trafficAlert: "Traffic alert",
    expiryAlert: "Expiry reminder",
    days: "days",
    sendTest: "Send test",
    sent: "Sent",
    testError: (code) => {
      const hit = /^(telegram|webhook)_http_(\d+)$/.exec(code);
      if (hit) {
        const n = Number(hit[2]);
        if (hit[1] === "telegram") {
          if (n === 401 || n === 404) return "Telegram rejected this token";
          if (n === 400) return "Telegram rejected this chat ID";
          if (n === 403) return "The bot may not message that chat";
          if (n === 429) return "Telegram is rate limiting, try again later";
          return `Telegram answered HTTP ${n}`;
        }
        if (n === 401 || n === 403) return "The webhook refused the request";
        if (n === 404) return "The webhook address does not exist";
        return `The webhook answered HTTP ${n}`;
      }
      if (code === "telegram_failed") return "Cannot reach Telegram";
      if (code === "webhook_failed") return "Cannot reach the webhook";
      return null;
    },
    errOffline: "Offline after must be a whole number from 0 to 86400",
    errTraffic: "Traffic alert must be a whole number from 0 to 100",
    errExpiry: "Expiry reminder must be a whole number from 0 to 365"
  },

  settings: {
    site: "Site",
    siteTitle: "Title",
    defaultTheme: "Default theme",
    globe: "Overview globe",
    globeOpen: "Expanded",
    globeShut: "Collapsed",
    region: "Region lookup",
    fromUrl: "Download from a link",
    mmdbUrl: "MMDB link",
    download: "Download",
    started: "Started",
    loaded: "Loaded",
    notLoaded: "Not loaded",
    dlFailed: (reason) => `Download failed: ${reason}`,
    unknownReason: "unknown reason",
    admin: "Administrator",
    username: "Username",
    newPassword: "New password",
    currentPassword: "Current password",
    currentHint: "needed to change",
    currentRequired: "Required",
    currentWrong: "Wrong",
    data: "Data",
    dataDir: "Data directory",
    database: "Database",
    backup: "Download backup",
    errUsername: "A username may only use letters, digits and . _ -",
    errUrl: "Enter a direct link starting with http or https",
    dlErrors: {
      connect_failed: "could not connect",
      tls_failed: "certificate check failed",
      https_unsupported: "this hub was built without TLS",
      send_failed: "transfer interrupted",
      read_failed: "transfer interrupted",
      timeout: "timed out",
      bad_response: "unreadable response",
      bad_redirect: "invalid redirect",
      insecure_redirect: "refused a redirect from https to http",
      too_many_redirects: "too many redirects",
      too_large: "file too large",
      truncated: "file incomplete",
      not_mmdb: "not an MMDB file",
      write_failed: "cannot write to the data directory",
      cancelled: "cancelled",
      out_of_memory: "out of memory",
      invalid_url: "invalid link"
    }
  },

  unsaved: "Unsaved changes",
  discard: "Discard",
  add: "Add",
  added: "Added",
  save: "Save",
  saved: "Saved",
  cancel: "Cancel",
  remove: "Remove",
  confirm: "Confirm",

  cal: {
    week: ["Mo", "Tu", "We", "Th", "Fr", "Sa", "Su"],
    title: (y, m) => `${monthName(m, "long")} ${y}`,
    open: "Open calendar",
    prevYear: "Previous year",
    prevMonth: "Previous month",
    nextMonth: "Next month",
    nextYear: "Next year",
    clear: "Clear",
    today: "Today"
  },

  copy: {
    copy: "Copy",
    copyWhat: (what) => `Copy ${what}`,
    copied: "Copied",
    selected: "Selected",
    selectedHint: "Selected, copy it by hand"
  }
});
