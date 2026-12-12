#include "culse/collector.h"
#include "culse/version.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/sock_diag.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <unistd.h>

static bool read_first_line(const char *path, char *buf, size_t cap) {
    if (path == NULL || buf == NULL || cap == 0U) return false;
    FILE *fp = fopen(path, "r");
    if (fp == NULL) return false;
    bool ok = (fgets(buf, (int)cap, fp) != NULL);
    fclose(fp);
    if (!ok) {
        buf[0] = '\0';
        return false;
    }
    size_t len = strlen(buf);
    while (len > 0U && (buf[len - 1U] == '\n' || buf[len - 1U] == '\r')) {
        buf[--len] = '\0';
    }
    return true;
}

static bool read_u64_file(const char *path, uint64_t *out) {
    char buf[64];
    if (!read_first_line(path, buf, sizeof(buf))) return false;
    char *end = NULL;
    unsigned long long v = strtoull(buf, &end, 10);
    if (end == buf) return false;
    *out = (uint64_t)v;
    return true;
}

static bool parse_meminfo_kb(const char *line, const char *prefix, size_t plen, uint64_t *out_bytes) {
    if (strncmp(line, prefix, plen) != 0) return false;
    const char *p = line + plen;
    while (*p == ' ' || *p == '\t') p++;
    char *end = NULL;
    unsigned long long kb = strtoull(p, &end, 10);
    if (end == p) return false;
    *out_bytes = (uint64_t)kb * 1024ULL;
    return true;
}

bool culse_parse_zram_mm_stat(const char *line,
                              uint64_t *out_orig,
                              uint64_t *out_compr,
                              uint64_t *out_mem) {
    if (line == NULL || out_orig == NULL || out_compr == NULL || out_mem == NULL) {
        return false;
    }
    unsigned long long orig = 0, compr = 0, mem = 0;
    if (sscanf(line, " %llu %llu %llu", &orig, &compr, &mem) != 3) {
        return false;
    }
    *out_orig = (uint64_t)orig;
    *out_compr = (uint64_t)compr;
    *out_mem = (uint64_t)mem;
    return true;
}

static void collect_os_release(char *family, size_t fcap, char *full, size_t fullcap) {
    culse_strlcpy(family, fcap, "Linux");
    culse_strlcpy(full, fullcap, "Linux");

    FILE *fp = fopen("/etc/os-release", "r");
    if (fp == NULL) return;

    char line[256];
    while (fgets(line, sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        while (len > 0U && (line[len - 1U] == '\n' || line[len - 1U] == '\r')) {
            line[--len] = '\0';
        }
        const char *val = NULL;
        char *dst = NULL;
        size_t cap = 0;
        if (strncmp(line, "ID=", 3U) == 0) {
            val = line + 3U; dst = family; cap = fcap;
        } else if (strncmp(line, "PRETTY_NAME=", 12U) == 0) {
            val = line + 12U; dst = full; cap = fullcap;
        } else {
            continue;
        }
        size_t vlen = strlen(val);
        if (vlen >= 2U && val[0] == '"' && val[vlen - 1U] == '"') {
            val++;
            vlen -= 2U;
        }
        if (vlen >= cap) vlen = cap - 1U;
        memcpy(dst, val, vlen);
        dst[vlen] = '\0';
    }
    fclose(fp);

    /* Capitalize os_family first letter (e.g. debian -> Debian, alpine -> Alpine) */
    if (family[0] != '\0') {
        family[0] = (char)toupper((unsigned char)family[0]);
    }
}

static void detect_virt(char *out, size_t cap) {
    struct stat st;
    if (stat("/proc/vz", &st) == 0 && stat("/proc/bc", &st) != 0) {
        culse_strlcpy(out, cap, "OpenVZ");
        return;
    }

    char line[256];
    FILE *fp = fopen("/proc/1/cgroup", "r");
    if (fp != NULL) {
        while (fgets(line, sizeof(line), fp) != NULL) {
            if (strstr(line, "lxc") != NULL) {
                fclose(fp);
                culse_strlcpy(out, cap, "LXC");
                return;
            }
            if (strstr(line, "docker") != NULL || strstr(line, "containerd") != NULL) {
                fclose(fp);
                culse_strlcpy(out, cap, "Docker");
                return;
            }
        }
        fclose(fp);
    }

    static const char *const dmi_paths[] = {
        "/sys/class/dmi/id/product_name",
        "/sys/class/dmi/id/sys_vendor"
    };
    for (size_t i = 0; i < sizeof(dmi_paths) / sizeof(dmi_paths[0]); i++) {
        if (!read_first_line(dmi_paths[i], line, sizeof(line))) continue;
        if (strstr(line, "KVM") != NULL || strstr(line, "QEMU") != NULL || strstr(line, "Bochs") != NULL) {
            culse_strlcpy(out, cap, "KVM"); return;
        }
        if (strstr(line, "VMware") != NULL) { culse_strlcpy(out, cap, "VMware"); return; }
        if (strstr(line, "Xen") != NULL) { culse_strlcpy(out, cap, "Xen"); return; }
        if (strstr(line, "VirtualBox") != NULL) { culse_strlcpy(out, cap, "VBox"); return; }
        if (strstr(line, "Microsoft") != NULL) { culse_strlcpy(out, cap, "Hyper-V"); return; }
        if (strstr(line, "OpenStack") != NULL) { culse_strlcpy(out, cap, "KVM"); return; }
        if (strstr(line, "Amazon") != NULL) { culse_strlcpy(out, cap, "AWS"); return; }
    }

    if (read_first_line("/proc/sys/kernel/osrelease", line, sizeof(line)) &&
        (strstr(line, "WSL") != NULL || strstr(line, "microsoft") != NULL)) {
        culse_strlcpy(out, cap, "WSL");
        return;
    }

    culse_strlcpy(out, cap, "Bare");
}

static uint32_t detect_cpu_quota_milli(uint16_t host_cores) {
    char buf[128];
    /* cgroup v2: "max 100000" or "200000 100000" */
    if (read_first_line("/sys/fs/cgroup/cpu.max", buf, sizeof(buf))) {
        if (strncmp(buf, "max", 3U) != 0) {
            unsigned long long quota = 0, period = 0;
            if (sscanf(buf, "%llu %llu", &quota, &period) == 2 && quota > 0ULL && period > 0ULL) {
                uint64_t milli = (uint64_t)((quota * 1000ULL) / period);
                if (milli > 0ULL && milli < (uint64_t)host_cores * 1000ULL) {
                    return (uint32_t)milli;
                }
            }
        }
    }
    /* cgroup v1 fallback */
    int64_t q = 0;
    uint64_t p = 0;
    if (read_first_line("/sys/fs/cgroup/cpu/cpu.cfs_quota_us", buf, sizeof(buf))) {
        q = strtoll(buf, NULL, 10);
        if (q > 0 && read_u64_file("/sys/fs/cgroup/cpu/cpu.cfs_period_us", &p) && p > 0ULL) {
            uint64_t milli = ((uint64_t)q * 1000ULL) / p;
            if (milli > 0ULL && milli < (uint64_t)host_cores * 1000ULL) {
                return (uint32_t)milli;
            }
        }
    }
    return (uint32_t)host_cores * 1000U;
}

static void collect_zram(uint64_t *orig_out, uint64_t *compr_out,
                         uint64_t *mem_out, uint64_t *total_out,
                         uint64_t *zram_swap_used_out) {
    *orig_out = 0;
    *compr_out = 0;
    *mem_out = 0;
    *total_out = 0;
    *zram_swap_used_out = 0;

    DIR *dir = opendir("/sys/block");
    bool saw_mm_stat = false;
    bool saw_disksize = false;
    if (dir != NULL) {
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (strncmp(ent->d_name, "zram", 4U) != 0) continue;

            char path[320];
            uint64_t disksize = 0;
            int n = snprintf(path, sizeof(path), "/sys/block/%s/disksize", ent->d_name);
            if (n > 0 && (size_t)n < sizeof(path) && read_u64_file(path, &disksize)) {
                *total_out += disksize;
                saw_disksize = true;
            }

            char line[256];
            n = snprintf(path, sizeof(path), "/sys/block/%s/mm_stat", ent->d_name);
            if (n > 0 && (size_t)n < sizeof(path) && read_first_line(path, line, sizeof(line))) {
                uint64_t o = 0, c = 0, m = 0;
                if (culse_parse_zram_mm_stat(line, &o, &c, &m)) {
                    *orig_out += o;
                    *compr_out += c;
                    *mem_out += m;
                    saw_mm_stat = true;
                }
            }
        }
        closedir(dir);
    }

    /* Inspect /proc/swaps to separate zram swap from disk swap */
    FILE *fp = fopen("/proc/swaps", "r");
    if (fp != NULL) {
        char line[256];
        if (fgets(line, sizeof(line), fp) != NULL) { /* skip header */
            while (fgets(line, sizeof(line), fp) != NULL) {
                char dev[128], type[32];
                unsigned long long size_kb = 0, used_kb = 0;
                if (sscanf(line, "%127s %31s %llu %llu", dev, type, &size_kb, &used_kb) == 4) {
                    if (strncmp(dev, "/dev/zram", 9U) == 0) {
                        *zram_swap_used_out += (uint64_t)used_kb * 1024ULL;
                        if (!saw_mm_stat) {
                            *orig_out += (uint64_t)used_kb * 1024ULL;
                            if (!saw_disksize) {
                                *total_out += (uint64_t)size_kb * 1024ULL;
                            }
                        }
                    }
                }
            }
        }
        fclose(fp);
    }
}

static void collect_memory(culse_collector_t *c, uint64_t *mem_used, uint64_t *mem_total,
                           uint64_t *swap_used, uint64_t *swap_total,
                           uint64_t zram_total, uint64_t zram_swap_used) {
    uint64_t m_tot = 0, m_avail = 0, m_free = 0, m_buf = 0, m_cache = 0;
    uint64_t s_tot = 0, s_free = 0;
    bool has_avail = false;

    FILE *fp = fopen("/proc/meminfo", "r");
    if (fp != NULL) {
        char line[256];
        unsigned found = 0U;
        while (fgets(line, sizeof(line), fp) != NULL) {
            if (line[0] == 'M') {
                if (parse_meminfo_kb(line, "MemTotal:", 9U, &m_tot)) found |= 1U;
                else if (parse_meminfo_kb(line, "MemAvailable:", 13U, &m_avail)) { has_avail = true; found |= 2U; }
                else if (parse_meminfo_kb(line, "MemFree:", 8U, &m_free)) found |= 4U;
            } else if (line[0] == 'B') {
                if (parse_meminfo_kb(line, "Buffers:", 8U, &m_buf)) found |= 8U;
            } else if (line[0] == 'C') {
                if (parse_meminfo_kb(line, "Cached:", 7U, &m_cache)) found |= 16U;
            } else if (line[0] == 'S') {
                if (parse_meminfo_kb(line, "SwapTotal:", 10U, &s_tot)) found |= 32U;
                else if (parse_meminfo_kb(line, "SwapFree:", 9U, &s_free)) found |= 64U;
            }
            if (found == 127U) break;
        }
        fclose(fp);
    }

    if (!has_avail) {
        m_avail = m_free + m_buf + m_cache;
    }
    uint64_t m_used = (m_tot > m_avail) ? (m_tot - m_avail) : 0ULL;

    /* Cache cgroup v2/v1 availability once to avoid 2-4 failed sysfs opens every 2s on bare/KVM hosts. */
    culse_cgroup_mode_t mode = c ? c->cg_mode : CULSE_CG_UNKNOWN;
    if (mode == CULSE_CG_UNKNOWN || mode == CULSE_CG_V2) {
        char buf[64];
        if (read_first_line("/sys/fs/cgroup/memory.max", buf, sizeof(buf))) {
            if (c) c->cg_mode = CULSE_CG_V2;
            if (strcmp(buf, "max") != 0) {
                uint64_t cg_max = (uint64_t)strtoull(buf, NULL, 10);
                uint64_t cg_cur = 0;
                if (cg_max > 0ULL && cg_max < m_tot &&
                    read_u64_file("/sys/fs/cgroup/memory.current", &cg_cur)) {
                    m_tot = cg_max;
                    m_used = (cg_cur <= cg_max) ? cg_cur : cg_max;
                }
            }
            goto cg_done;
        }
        if (mode == CULSE_CG_V2) goto cg_done;
    }
    if (mode == CULSE_CG_UNKNOWN || mode == CULSE_CG_V1) {
        uint64_t cg_max = 0, cg_cur = 0;
        if (read_u64_file("/sys/fs/cgroup/memory/memory.limit_in_bytes", &cg_max)) {
            if (c) c->cg_mode = CULSE_CG_V1;
            if (cg_max > 0ULL && cg_max < m_tot &&
                read_u64_file("/sys/fs/cgroup/memory/memory.usage_in_bytes", &cg_cur)) {
                m_tot = cg_max;
                m_used = (cg_cur <= cg_max) ? cg_cur : cg_max;
            }
            goto cg_done;
        }
    }
    if (c && c->cg_mode == CULSE_CG_UNKNOWN) c->cg_mode = CULSE_CG_NONE;
cg_done:;

    /* Separate disk swap from zram swap */
    uint64_t raw_swap_used = (s_tot > s_free) ? (s_tot - s_free) : 0ULL;
    uint64_t disk_swap_total = (s_tot > zram_total) ? (s_tot - zram_total) : 0ULL;
    uint64_t disk_swap_used = (raw_swap_used > zram_swap_used) ? (raw_swap_used - zram_swap_used) : 0ULL;
    if (disk_swap_used > disk_swap_total) disk_swap_used = disk_swap_total;

    *mem_total = m_tot;
    *mem_used = m_used;
    *swap_total = disk_swap_total;
    *swap_used = disk_swap_used;
}

static bool is_ignored_fstype(const char *fs) {
    static const char *const ignored[] = {
        "tmpfs", "devtmpfs", "proc", "sysfs", "cgroup", "cgroup2", "devpts",
        "mqueue", "hugetlbfs", "debugfs", "tracefs", "securityfs", "pstore",
        "autofs", "squashfs", "ramfs", "rpc_pipefs", "configfs", "fusectl",
        "binfmt_misc", "efivarfs", "nsfs", "bpf", "selinuxfs", "9p", "drvfs",
        "nfs", "nfs4", "cifs", "smb3", "sshfs"
    };
    for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
        if (strcmp(fs, ignored[i]) == 0) return true;
    }
    return strncmp(fs, "fuse.", 5U) == 0;
}

static void collect_disk(uint64_t *used_out, uint64_t *total_out) {
    *used_out = 0;
    *total_out = 0;

    dev_t seen_devs[64];
    size_t seen_cnt = 0;

    FILE *fp = fopen("/proc/mounts", "r");
    if (fp != NULL) {
        char line[512];
        while (fgets(line, sizeof(line), fp) != NULL) {
            char dev[128], mnt[256], fstype[64];
            if (sscanf(line, "%127s %255s %63s", dev, mnt, fstype) != 3) continue;
            if (is_ignored_fstype(fstype)) continue;
            if (strncmp(mnt, "/proc", 5U) == 0 || strncmp(mnt, "/sys", 4U) == 0 ||
                strncmp(mnt, "/dev", 4U) == 0 || strncmp(mnt, "/run", 4U) == 0) {
                continue;
            }
            struct stat st;
            if (stat(mnt, &st) != 0) continue;
            bool dup = false;
            for (size_t i = 0; i < seen_cnt; i++) {
                if (seen_devs[i] == st.st_dev) { dup = true; break; }
            }
            if (dup) continue;
            if (seen_cnt < sizeof(seen_devs) / sizeof(seen_devs[0])) {
                seen_devs[seen_cnt++] = st.st_dev;
            }
            struct statvfs vfs;
            if (statvfs(mnt, &vfs) == 0 && vfs.f_blocks > 0) {
                uint64_t fr = (uint64_t)(vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize);
                uint64_t tot = (uint64_t)vfs.f_blocks * fr;
                uint64_t fre = (uint64_t)vfs.f_bfree * fr;
                *total_out += tot;
                *used_out += (tot > fre) ? (tot - fre) : 0ULL;
            }
        }
        fclose(fp);
    }

    if (*total_out == 0ULL) {
        struct statvfs vfs;
        if (statvfs("/", &vfs) == 0 && vfs.f_blocks > 0) {
            uint64_t fr = (uint64_t)(vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize);
            *total_out = (uint64_t)vfs.f_blocks * fr;
            uint64_t fre = (uint64_t)vfs.f_bfree * fr;
            *used_out = (*total_out > fre) ? (*total_out - fre) : 0ULL;
        }
    }
}

static bool is_virtual_iface(const char *name) {
    if (strcmp(name, "lo") == 0) return true;
    static const char *const prefixes[] = {
        "veth", "docker", "br-", "virbr", "cni", "flannel", "kube", "podman", "tap", "vnet"
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        if (strncmp(name, prefixes[i], strlen(prefixes[i])) == 0) return true;
    }
    return false;
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static uint64_t fnv1a_64(uint64_t h, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    h ^= 0xFFU;
    h *= 1099511628211ULL;
    return h;
}

static bool sysfs_has(const char *root, const char *name, const char *sub) {
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/%s/%s", root, name, sub);
    if (n <= 0 || (size_t)n >= sizeof(path)) return false;
    struct stat st;
    return stat(path, &st) == 0;
}

/*
 * True when the interface sits on top of other interfaces (bridge, bond, VLAN, macvlan ...):
 * the kernel lists each device below it as a lower_<name> entry. Counting the upper device as
 * well as its members would bill the same bytes twice.
 */
static bool iface_is_upper(const char *root, const char *name) {
    if (sysfs_has(root, name, "bridge") || sysfs_has(root, name, "bonding") ||
        sysfs_has(root, name, "brif")) {
        return true;
    }
    char dir[512];
    int n = snprintf(dir, sizeof(dir), "%s/%s", root, name);
    if (n <= 0 || (size_t)n >= sizeof(dir)) return false;
    DIR *d = opendir(dir);
    if (d == NULL) return false;
    bool upper = false;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "lower_", 6) == 0) {
            upper = true;
            break;
        }
    }
    closedir(d);
    return upper;
}

culse_err_t culse_net_totals_from(const char *proc_net_dev, const char *sys_class_net,
                                  uint64_t *rx_total, uint64_t *tx_total, uint64_t *iface_hash) {
    if (proc_net_dev == NULL || sys_class_net == NULL || rx_total == NULL || tx_total == NULL ||
        iface_hash == NULL) {
        return CULSE_ERR_INVAL;
    }
    *rx_total = 0;
    *tx_total = 0;
    *iface_hash = 0;

    char ifnames[32][32];
    const char *ifptrs[32];
    size_t ifcnt = 0;

    FILE *fp = fopen(proc_net_dev, "r");
    if (fp != NULL) {
        char line[512];
        int lineno = 0;
        while (fgets(line, sizeof(line), fp) != NULL) {
            if (++lineno <= 2) continue;
            char *colon = strchr(line, ':');
            if (colon == NULL) continue;
            *colon = '\0';
            char *name = line;
            while (*name != '\0' && isspace((unsigned char)*name)) name++;
            if (*name == '\0' || is_virtual_iface(name)) continue;
            if (strchr(name, '/') != NULL || iface_is_upper(sys_class_net, name)) continue;

            unsigned long long rx_b = 0, tx_b = 0, dummy = 0;
            if (sscanf(colon + 1, " %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                       &rx_b, &dummy, &dummy, &dummy, &dummy, &dummy, &dummy, &dummy, &tx_b) == 9) {
                *rx_total += (uint64_t)rx_b;
                *tx_total += (uint64_t)tx_b;
                if (ifcnt < 32U) {
                    culse_strlcpy(ifnames[ifcnt], sizeof(ifnames[ifcnt]), name);
                    ifptrs[ifcnt] = ifnames[ifcnt];
                    ifcnt++;
                }
            }
        }
        fclose(fp);
    } else {
        return CULSE_ERR_IO;
    }

    if (ifcnt > 1U) {
        qsort(ifptrs, ifcnt, sizeof(ifptrs[0]), cmp_str_ptr);
    }
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < ifcnt; i++) {
        h = fnv1a_64(h, ifptrs[i]);
    }
    *iface_hash = h;
    return CULSE_OK;
}

static void collect_network(culse_collector_t *c,
                            uint64_t *rx_bps, uint64_t *tx_bps,
                            uint64_t *rx_total, uint64_t *tx_total,
                            uint64_t *iface_hash_out) {
    *rx_bps = 0;
    *tx_bps = 0;
    (void)culse_net_totals_from("/proc/net/dev", "/sys/class/net", rx_total, tx_total, iface_hash_out);
    uint64_t h = *iface_hash_out;

    uint64_t now_ms = culse_now_mono_ms();
    if (c != NULL && c->has_net_prev && c->prev_iface_hash == h && now_ms > c->prev_net_ms) {
        uint64_t dt_ms = now_ms - c->prev_net_ms;
        if (*rx_total >= c->prev_net_rx) {
            *rx_bps = ((*rx_total - c->prev_net_rx) * 1000ULL) / dt_ms;
        }
        if (*tx_total >= c->prev_net_tx) {
            *tx_bps = ((*tx_total - c->prev_net_tx) * 1000ULL) / dt_ms;
        }
    }
    if (c != NULL) {
        c->has_net_prev = true;
        c->prev_net_ms = now_ms;
        c->prev_net_rx = *rx_total;
        c->prev_net_tx = *tx_total;
        c->prev_iface_hash = h;
    }
}

static int open_netlink_diag(void) {
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_SOCK_DIAG);
    if (fd < 0) return -1;
    struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

static bool netlink_count_sockets_fd(int fd, uint32_t seq, uint8_t family, uint8_t proto, uint32_t *out_count) {
    if (fd < 0) return false;

    struct {
        struct nlmsghdr nlh;
        struct inet_diag_req_v2 req;
    } msg;
    memset(&msg, 0, sizeof(msg));
    msg.nlh.nlmsg_len = sizeof(msg);
    msg.nlh.nlmsg_type = SOCK_DIAG_BY_FAMILY;
    msg.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    msg.nlh.nlmsg_seq = seq;
    msg.req.sdiag_family = family;
    msg.req.sdiag_protocol = proto;
    msg.req.idiag_states = 0xFFFFFFFFU;

    struct sockaddr_nl nladdr;
    memset(&nladdr, 0, sizeof(nladdr));
    nladdr.nl_family = AF_NETLINK;

    if (sendto(fd, &msg, sizeof(msg), 0, (struct sockaddr *)&nladdr, sizeof(nladdr)) < 0) {
        return false;
    }

    uint32_t count = 0;
    _Alignas(struct nlmsghdr) uint8_t buf[8192];
    bool done = false;
    bool ok = true;

    while (!done) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            ok = false;
            break;
        }
        size_t rem = (size_t)n;
        for (const struct nlmsghdr *h = (const struct nlmsghdr *)buf;
             NLMSG_OK(h, rem);
             h = NLMSG_NEXT(h, rem)) {
            if (h->nlmsg_type == NLMSG_DONE) {
                done = true;
                break;
            }
            if (h->nlmsg_type == NLMSG_ERROR) {
                ok = false;
                done = true;
                break;
            }
            if (h->nlmsg_type == SOCK_DIAG_BY_FAMILY) {
                count++;
            }
        }
    }

    if (ok) *out_count = count;
    return ok;
}

static uint32_t count_proc_net_lines(const char *path) {
    FILE *fp = fopen(path, "r");
    if (fp == NULL) return 0U;
    uint32_t lines = 0;
    char buf[512];
    while (fgets(buf, sizeof(buf), fp) != NULL) {
        lines++;
    }
    fclose(fp);
    return lines > 0U ? (lines - 1U) : 0U;
}

/* O(1) kernel socket counter via /proc/net/sockstat{,6} (~120 B total vs 4 full Netlink dumps). */
static bool read_sockstat_file(const char *path, const char *tcp_pfx, const char *udp_pfx,
                               uint32_t *tcp_out, uint32_t *udp_out) {
    FILE *fp = fopen(path, "r");
    if (fp == NULL) return false;
    char line[160];
    bool got = false;
    size_t tlen = strlen(tcp_pfx), ulen = strlen(udp_pfx);
    while (fgets(line, sizeof(line), fp) != NULL) {
        unsigned int n = 0;
        if (strncmp(line, tcp_pfx, tlen) == 0 && sscanf(line + tlen, "%u", &n) == 1) {
            *tcp_out = n;
            got = true;
        } else if (strncmp(line, udp_pfx, ulen) == 0 && sscanf(line + ulen, "%u", &n) == 1) {
            *udp_out = n;
            got = true;
        }
    }
    fclose(fp);
    return got;
}

static void collect_conns(culse_collector_t *c, uint32_t *tcp_out, uint32_t *udp_out) {
    uint32_t st4 = 0, su4 = 0, st6 = 0, su6 = 0;
    if (read_sockstat_file("/proc/net/sockstat", "TCP: inuse ", "UDP: inuse ", &st4, &su4)) {
        (void)read_sockstat_file("/proc/net/sockstat6", "TCP6: inuse ", "UDP6: inuse ", &st6, &su6);
        *tcp_out = st4 + st6;
        *udp_out = su4 + su6;
        return;
    }

    int fd = -1;
    bool owned = false;
    uint32_t seq_base = 1U;

    if (c != NULL) {
        if (c->nl_state == CULSE_NL_UNTRIED) {
            c->nl_fd = open_netlink_diag();
            c->nl_state = (c->nl_fd >= 0) ? CULSE_NL_ACTIVE : CULSE_NL_FALLBACK;
        }
        if (c->nl_state == CULSE_NL_ACTIVE) {
            fd = c->nl_fd;
            seq_base = ++c->nl_seq;
        }
    } else {
        fd = open_netlink_diag();
        owned = (fd >= 0);
    }

    if (fd >= 0) {
        uint32_t t4 = 0, t6 = 0, u4 = 0, u6 = 0;
        if (netlink_count_sockets_fd(fd, seq_base, AF_INET, IPPROTO_TCP, &t4) &&
            netlink_count_sockets_fd(fd, seq_base + 1U, AF_INET, IPPROTO_UDP, &u4)) {
            (void)netlink_count_sockets_fd(fd, seq_base + 2U, AF_INET6, IPPROTO_TCP, &t6);
            (void)netlink_count_sockets_fd(fd, seq_base + 3U, AF_INET6, IPPROTO_UDP, &u6);
            if (c != NULL) c->nl_seq += 3U;
            if (owned) close(fd);
            *tcp_out = t4 + t6;
            *udp_out = u4 + u6;
            return;
        }
        if (owned) {
            close(fd);
        } else if (c != NULL) {
            close(c->nl_fd);
            c->nl_fd = -1;
            c->nl_state = CULSE_NL_FALLBACK;
        }
    }

    *tcp_out = count_proc_net_lines("/proc/net/tcp") + count_proc_net_lines("/proc/net/tcp6");
    *udp_out = count_proc_net_lines("/proc/net/udp") + count_proc_net_lines("/proc/net/udp6");
}

static uint16_t collect_cpu_permille(culse_collector_t *c) {
    char line[256];
    if (!read_first_line("/proc/stat", line, sizeof(line))) return 0U;
    unsigned long long user = 0, nice = 0, sys = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
    int got = sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                     &user, &nice, &sys, &idle, &iowait, &irq, &softirq, &steal);
    if (got < 4) return 0U;

    uint64_t busy = (uint64_t)(user + nice + sys + irq + softirq + steal);
    uint64_t total = busy + (uint64_t)(idle + iowait);
    uint16_t permille = 0U;

    if (c != NULL && c->has_cpu_prev && total > c->prev_cpu_total) {
        uint64_t db = (busy >= c->prev_cpu_busy) ? (busy - c->prev_cpu_busy) : 0ULL;
        uint64_t dt = total - c->prev_cpu_total;
        uint64_t pm = (db * 1000ULL) / dt;
        if (pm > 1000ULL) pm = 1000ULL;
        permille = (uint16_t)pm;
    }
    if (c != NULL) {
        c->has_cpu_prev = true;
        c->prev_cpu_busy = busy;
        c->prev_cpu_total = total;
    }
    return permille;
}

void culse_collector_init(culse_collector_t *c) {
    if (c != NULL) {
        memset(c, 0, sizeof(*c));
        c->nl_state = CULSE_NL_UNTRIED;
        c->nl_fd = -1;
    }
}

void culse_collector_destroy(culse_collector_t *c) {
    if (c == NULL) return;
    if (c->nl_fd >= 0) {
        close(c->nl_fd);
        c->nl_fd = -1;
    }
    c->nl_state = CULSE_NL_UNTRIED;
}

/*
 * Local source address the kernel would pick for the default route.
 * connect() on a datagram socket only performs a route lookup; no packet is sent.
 * The destinations are the RFC 5737 / RFC 3849 documentation prefixes.
 */
static void route_source_addr(int family, char *out, size_t cap) {
    out[0] = '\0';
    int fd = socket(family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;

    struct sockaddr_storage ss;
    socklen_t slen;
    memset(&ss, 0, sizeof(ss));
    if (family == AF_INET) {
        struct sockaddr_in *a = (struct sockaddr_in *)&ss;
        a->sin_family = AF_INET;
        a->sin_port = htons(9U);
        (void)inet_pton(AF_INET, "192.0.2.1", &a->sin_addr);
        slen = (socklen_t)sizeof(*a);
    } else {
        struct sockaddr_in6 *a = (struct sockaddr_in6 *)&ss;
        a->sin6_family = AF_INET6;
        a->sin6_port = htons(9U);
        (void)inet_pton(AF_INET6, "2001:db8::1", &a->sin6_addr);
        slen = (socklen_t)sizeof(*a);
    }

    if (connect(fd, (const struct sockaddr *)&ss, slen) == 0) {
        struct sockaddr_storage local;
        socklen_t llen = (socklen_t)sizeof(local);
        memset(&local, 0, sizeof(local));
        if (getsockname(fd, (struct sockaddr *)&local, &llen) == 0) {
            const void *addr = (family == AF_INET)
                ? (const void *)&((const struct sockaddr_in *)&local)->sin_addr
                : (const void *)&((const struct sockaddr_in6 *)&local)->sin6_addr;
            if (inet_ntop(family, addr, out, (socklen_t)cap) == NULL) out[0] = '\0';
        }
    }
    close(fd);
}

culse_err_t culse_collect_hello(culse_msg_hello_t *out) {
    if (out == NULL) return CULSE_ERR_INVAL;
    memset(out, 0, sizeof(*out));

    culse_strlcpy(out->agent_ver, sizeof(out->agent_ver), CULSE_VERSION);
    collect_os_release(out->os_family, sizeof(out->os_family), out->os_full, sizeof(out->os_full));

    struct utsname uts;
    if (uname(&uts) == 0) {
        culse_strlcpy(out->kernel, sizeof(out->kernel), uts.release);
        culse_strlcpy(out->arch, sizeof(out->arch), uts.machine);
    }
    detect_virt(out->virt, sizeof(out->virt));
    (void)read_first_line("/proc/sys/kernel/random/boot_id", out->boot_id, sizeof(out->boot_id));
    route_source_addr(AF_INET, out->ipv4, sizeof(out->ipv4));
    route_source_addr(AF_INET6, out->ipv6, sizeof(out->ipv6));

    long nproc = sysconf(_SC_NPROCESSORS_ONLN);
    out->cpu_cores = (nproc > 0 && nproc <= 65535L) ? (uint16_t)nproc : 1U;
    out->cpu_quota_milli = detect_cpu_quota_milli(out->cpu_cores);

    uint64_t zorig = 0, zcompr = 0, zmem = 0, ztot = 0, zswap = 0;
    collect_zram(&zorig, &zcompr, &zmem, &ztot, &zswap);
    out->zram_total_bytes = ztot;

    uint64_t mused = 0, sused = 0, dused = 0;
    collect_memory(NULL, &mused, &out->mem_total_bytes, &sused, &out->swap_total_bytes, ztot, zswap);
    collect_disk(&dused, &out->disk_total_bytes);
    return CULSE_OK;
}

culse_err_t culse_collect_metrics(culse_collector_t *c, culse_msg_metrics_t *out) {
    if (out == NULL) return CULSE_ERR_INVAL;
    memset(out, 0, sizeof(*out));

    uint64_t now_ms = culse_now_mono_ms();
    out->ts_mono_ms = now_ms;
    out->cpu_permille = collect_cpu_permille(c);

    char buf[128];
    if (read_first_line("/proc/uptime", buf, sizeof(buf))) {
        double up = strtod(buf, NULL);
        if (up > 0.0) out->uptime_sec = (uint64_t)up;
    }

    if (read_first_line("/proc/loadavg", buf, sizeof(buf))) {
        double l1 = 0.0, l5 = 0.0, l15 = 0.0;
        unsigned int run_p = 0, tot_p = 0;
        if (sscanf(buf, "%lf %lf %lf %u/%u", &l1, &l5, &l15, &run_p, &tot_p) >= 3) {
            out->load1_x100  = (uint16_t)(l1 * 100.0 > 65535.0 ? 65535.0 : (l1 < 0 ? 0 : l1 * 100.0));
            out->load5_x100  = (uint16_t)(l5 * 100.0 > 65535.0 ? 65535.0 : (l5 < 0 ? 0 : l5 * 100.0));
            out->load15_x100 = (uint16_t)(l15 * 100.0 > 65535.0 ? 65535.0 : (l15 < 0 ? 0 : l15 * 100.0));
            out->procs = tot_p;
        }
    }

    /* Avoid opendir("/sys/block") every 2s when no zram exists; re-probe once per 60s. */
    uint64_t zswap_used = 0;
    if (c == NULL || c->zram_present || c->last_zram_probe_ms == 0ULL ||
        (now_ms - c->last_zram_probe_ms) >= 60000ULL) {
        collect_zram(&out->zram_orig_bytes, &out->zram_compr_bytes,
                     &out->zram_mem_bytes, &out->zram_total_bytes, &zswap_used);
        if (c != NULL) {
            c->last_zram_probe_ms = now_ms;
            c->zram_present = (out->zram_total_bytes > 0ULL || out->zram_orig_bytes > 0ULL);
        }
    }
    collect_memory(c, &out->mem_used_bytes, &out->mem_total_bytes,
                   &out->swap_used_bytes, &out->swap_total_bytes,
                   out->zram_total_bytes, zswap_used);
    /* Disk usage changes slowly: refresh every 20s instead of scanning /proc/mounts + statvfs every 2s. */
    if (c != NULL && c->last_disk_ms != 0ULL && (now_ms - c->last_disk_ms) < 20000ULL) {
        out->disk_used_bytes = c->cached_disk_used;
        out->disk_total_bytes = c->cached_disk_total;
    } else {
        collect_disk(&out->disk_used_bytes, &out->disk_total_bytes);
        if (c != NULL) {
            c->last_disk_ms = now_ms;
            c->cached_disk_used = out->disk_used_bytes;
            c->cached_disk_total = out->disk_total_bytes;
        }
    }
    collect_network(c, &out->net_rx_bps, &out->net_tx_bps,
                    &out->net_rx_total, &out->net_tx_total, &out->iface_hash);
    collect_conns(c, &out->tcp_conns, &out->udp_conns);
    return CULSE_OK;
}
