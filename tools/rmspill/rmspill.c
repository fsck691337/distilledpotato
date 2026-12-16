/* rmspill.so: LD_PRELOAD shim on the RM ioctl ABI (nvos.h, 620.85.02). Logs like rmlog.so and, when RMSPILL is set,
 * rewrites chosen NV_ESC_RM_VID_HEAP_CONTROL / NVOS32_FUNCTION_ALLOC_SIZE (fn 2) requests from LOCATION_VIDMEM to LOCATION_PCI.
 * Build: gcc -O2 -Wall -shared -fPIC -o rmspill.so rmspill.c -ldl -lpthread
 *
 * Environment
 *   RMLOG=<prefix>      log to <prefix>.<pid> (same lines as rmlog.so, plus mapmem/free/spill lines). Unset: no per-call log.
 *   RMSPILL=<rules>     rules separated by ';'. Unset or empty: nothing is rewritten. Any parse error: nothing is rewritten.
 *     rule = comma-separated key=value; flags, attr, attr2 are required and matched exactly against the request.
 *       type=N          request type (default 0). Only types 0 IMAGE, 2 TEXTURE, 6 DMA, 11 SHADER_PROGRAM are accepted.
 *       flags=X attr=X attr2=X   exact request fields (hex with 0x, or decimal).
 *       min=S max=S     inclusive range on the requested size (S: number with optional K, M or G suffix, binary units).
 *       skip=N          let the first N matching requests pass through untouched.
 *       count=N         rewrite at most N requests.
 *       cap=S           rewrite at most S bytes in total (a request that would go past the cap passes through).
 *       live=S          keep at most S rewritten bytes alive at a time (freed ones make room again).
 *       persist         allow requests that carry NVOS32_ALLOC_FLAGS_PERSISTENT_VIDMEM (refused otherwise; cleared on rewrite).
 *     The first rule that matches a request decides it. Requests that match no rule pass through untouched.
 *   RMSPILL_PAGE=keep|4k|default        ATTR_PAGE_SIZE of the rewritten request (default keep).
 *   RMSPILL_COHERENCY=keep|uc|wc|cached ATTR_COHERENCY of the rewritten request (default keep).
 *   RMSPILL_POOL=S      keep up to S bytes of freed rewritten blocks and hand them out again for the same request (default 0: off).
 *                       A kept block is held by a duplicate handle (NV_ESC_RM_DUP_OBJECT); its old contents are NOT cleared.
 *   RMSPILL_WHO=FLAGS,ATTR,SIZE[,N]   log who makes fn 2 requests of this shape: for the first N (default 40) after 2000 seen, the words
 *                       on the Unix stack and on the Windows stack (Wine: TEB at gs) that point into executable mappings, as
 *                       "who u|w module+offset ...", nearest caller first. Return addresses and stale words alike. Needs RMLOG.
 *   RMSPILL_NORETRY=1   on a failed rewritten alloc, return the failure. Default: re-issue the original vidmem request.
 *   Reply rewrites, all off by default (the driver is told the truth):
 *     RMSPILL_LIE_LOC=1      reply attr says LOCATION_VIDMEM.
 *     RMSPILL_LIE_OFFSET=X   reply offset = X (sysmem replies 0, vidmem replies the FB offset).
 *     RMSPILL_LIE_FORMAT=X   reply format = X.
 *     RMSPILL_LIE_D01=1      NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE on a spilled handle answers VIDMEM instead of SYSMEM.
 *   Example: RMSPILL='flags=0x0001c10d,attr=0x09000000,attr2=0x4,count=1,cap=16M,persist'
 *
 * Log lines added to rmlog's: "spill" (rule, handle, size, attr/attr2/flags before -> after), "spill-out" (RM's reply and any
 * patched fields), "spill-fail", "spill-retry", "refuse" (a rule matched but a guard said no), "spill-free", "spill-d01",
 * "spill-keep" (a freed block went to the pool), "spill-reuse" (a request got one), "free" (every RM_FREE).
 * heap-out, mapdma, spill-keep, spill-reuse and free lines end in "us N t N": the call's time and CLOCK_MONOTONIC ms.
 * "mapmem" (NV_ESC_RM_MAP_MEMORY, i.e. a CPU mapping request). Totals per rule go to the log and stderr at exit.
 *
 * Never rewritten: fn other than 2, ioctl size other than sizeof(NVOS32_PARAMETERS), hVASpace set, location not VIDMEM,
 * virtual/fixed/protected/encrypted/begin-end/sparse flags, display/ISO types and attr2 bits, compression required,
 * zcull, block-linear format, huge pages with RMSPILL_PAGE=keep, PERSISTENT_VIDMEM without "persist".
 * USERD and channel memory have no marker in NVOS32; they are only excluded by the exact-shape rule.
 * Stock references are src/... paths under nvidia-open 620.85.02. 64-bit only. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>

#if !defined(__LP64__)
#error "rmspill is 64-bit only"
#endif

/* NVOS32_PARAMETERS offsets, checked with offsetof against src/common/sdk/nvidia/inc/nvos.h */
#define OS32_SIZE 184
#define O_HROOT 0
#define O_HPARENT 4
#define O_FN 8
#define O_HVAS 12
#define O_IVC 16
#define O_STATUS 20
#define O_HMEM 44
#define O_TYPE 48
#define O_FLAGS 52
#define O_ATTR 56
#define O_FORMAT 60
#define O_COMPR 64
#define O_SIZE 88
#define O_ALIGN 96
#define O_OFFSET 104
#define O_LIMIT 112
#define O_ATTR2 144

/* NVOS32_ATTR_* / ATTR2_* fields (nvos.h:925-1347) as shift, width */
#define FLD(v, s, n) (((v) >> (s)) & ((1u << (n)) - 1))
#define SETF(v, s, n, x) (((v) & ~(((1u << (n)) - 1) << (s))) | ((uint32_t)(x) << (s)))
#define A_COMPR_COVG 3, 1
#define A_AA 4, 4
#define A_ZCULL 10, 2
#define A_COMPR 12, 2
#define A_RSVD_HEAP 14, 1
#define A_FORMAT 16, 2
#define A_PAGE 23, 2
#define A_LOC 25, 2
#define A_PHYS 27, 2
#define A_COH 29, 3
#define A2_ZBC 0, 2
#define A2_32BIT 6, 1
#define A2_NUMA 7, 1
#define A2_SMMU 8, 2
#define A2_CARVEOUT 10, 1
#define A2_INTERNAL 14, 1
#define A2_NISO 16, 1
#define A2_ISO 18, 1
#define A2_OFFLINE 19, 1
#define A2_HUGE 20, 2
#define A2_PROT_USER 22, 1
#define A2_PROT_DEV 23, 1
#define A2_MEMPROT 25, 2
#define A2_SUBHEAP 27, 1
#define A2_LOCALIZED 29, 2
#define A2_PHYS_RM 31, 1
#define F(v, f) FLD(v, f)
#define SET(v, f, x) SETF(v, f, x)

/* NVOS32_ALLOC_FLAGS_* (nvos.h:1462-1513) */
#define FL_FIXED 0x00000010u
#define FL_LAZY 0x00000400u
#define FL_PERSISTENT 0x00010000u
#define FL_BEGIN_END 0x00020000u
#define FL_CIPHER 0x00040000u
#define FL_VIRTUAL 0x00080000u
#define FL_INTERNAL_INDEX 0x00100000u
#define FL_ZCULL_COVG 0x00200000u
#define FL_EXT_MANAGED 0x00400000u
#define FL_DEDICATED_PDE 0x00800000u
#define FL_PROTECTED 0x01000000u
#define FL_MAXIMIZE 0x02000000u
#define FL_SPARSE 0x04000000u
#define FL_DEV_RO 0x08000000u
#define FL_SKIP_RES 0x10000000u
#define FL_PTES_SYSMEM 0x20000000u
#define FL_WPR 0xc0000000u
#define FL_VIRTUAL_ONLY (FL_VIRTUAL | FL_LAZY | FL_EXT_MANAGED | FL_SPARSE | FL_MAXIMIZE | FL_PTES_SYSMEM)

static int (*real_ioctl)(int, unsigned long, ...);
static int logfd = -1, enabled;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    uint32_t type, flags, attr, attr2;
    uint64_t min, max, skip, count, cap, livecap;
    int persist;
    uint64_t seen, skipped, refused, spilled, bytes, reserved, inflight, failed, retried, freed, freedbytes;
    uint32_t lastst;
} rule_t;
#define MAXR 8
static rule_t rules[MAXR];
static int nrules;
static int opt_page, opt_coh = -1, opt_noretry, lie_loc, lie_offset, lie_format, lie_d01;
static uint64_t lie_offset_v;
static uint32_t lie_format_v;
static uint64_t badabi;
static uint32_t who_flags, who_attr; static uint64_t who_size, who_left, who_seen;

/* freed rewritten blocks kept for reuse, under mu. ask = the rewritten request, reply = RM's answer to it. */
#define POOLMAX 512
typedef struct { uint32_t c, parent, h; int rule; uint64_t sz; unsigned char ask[OS32_SIZE], reply[OS32_SIZE]; } kept_t;
static kept_t pool[POOLMAX];
static int npool;
static uint32_t poolseq;
static uint64_t opt_pool, poolbytes, reused, keptn;

/* spilled handles: (client, memory) -> size; open addressing, tombstones, under mu */
#define HT 8192
#define TOMB 0xffffffffu
static struct { uint32_t c, h; uint64_t sz; int rule; unsigned char *io; } ht[HT];   /* io: ask then reply, 2 * OS32_SIZE */
static volatile int live;

static uint32_t w(const void *b, unsigned o) { uint32_t v; memcpy(&v, (const char *)b + o, 4); return v; }
static uint64_t q(const void *b, unsigned o) { uint64_t v; memcpy(&v, (const char *)b + o, 8); return v; }
static void pw(void *b, unsigned o, uint32_t v) { memcpy((char *)b + o, &v, 4); }
static void pq(void *b, unsigned o, uint64_t v) { memcpy((char *)b + o, &v, 8); }

static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000ull + t.tv_nsec / 1000; }
typedef struct { char b[768]; int n; } line_t;
static void app(line_t *l, const char *fmt, ...) {
    if (l->n >= (int)sizeof l->b - 1) return;
    va_list ap; va_start(ap, fmt);
    int k = vsnprintf(l->b + l->n, sizeof l->b - l->n, fmt, ap);
    va_end(ap);
    if (k > 0) l->n = l->n + k < (int)sizeof l->b - 1 ? l->n + k : (int)sizeof l->b - 1;
}
static void emit(int fd, line_t *l) {
    if (fd < 0) return;
    if (l->n == 0 || l->b[l->n - 1] != '\n') { if (l->n >= (int)sizeof l->b - 1) l->n = sizeof l->b - 2; l->b[l->n++] = '\n'; }
    ssize_t r = write(fd, l->b, l->n); (void)r;
}
static void lg(const char *fmt, ...) {
    if (logfd < 0) return;
    line_t l = {.n = 0};
    va_list ap; va_start(ap, fmt);
    int k = vsnprintf(l.b, sizeof l.b, fmt, ap);
    va_end(ap);
    l.n = k < 0 ? 0 : k < (int)sizeof l.b - 1 ? k : (int)sizeof l.b - 1;
    emit(logfd, &l);
}

static unsigned hslot(uint32_t c, uint32_t h) { return ((c * 0x9e3779b1u) ^ (h * 0x85ebca6bu)) & (HT - 1); }
static int ht_find(uint32_t c, uint32_t h) {
    for (unsigned i = hslot(c, h), k = 0; k < HT; k++, i = (i + 1) & (HT - 1)) {
        if (ht[i].c == 0 && ht[i].h == 0) return -1;
        if (ht[i].c == c && ht[i].h == h) return i;
    }
    return -1;
}
static void ht_put(uint32_t c, uint32_t h, uint64_t sz, int rule, unsigned char *io) {
    if (ht_find(c, h) >= 0) { free(io); return; }
    for (unsigned i = hslot(c, h), k = 0; k < HT; k++, i = (i + 1) & (HT - 1))
        if ((ht[i].c == 0 && ht[i].h == 0) || (ht[i].c == TOMB && ht[i].h == TOMB)) { ht[i].c = c; ht[i].h = h; ht[i].sz = sz; ht[i].rule = rule; ht[i].io = io; live++; return; }
    free(io);
    lg("spill-warn handle table full, h %x not tracked\n", h);
}
static int ht_del(uint32_t c, uint32_t h, uint64_t *sz) {
    int i = ht_find(c, h);
    if (i < 0) return -1;
    int r = ht[i].rule; if (sz) *sz = ht[i].sz;
    free(ht[i].io); ht[i].io = NULL;
    ht[i].c = ht[i].h = TOMB; live--;
    return r;
}

static int parse_num(const char *s, uint64_t *v) {
    char *e; errno = 0;
    unsigned long long x = strtoull(s, &e, 0);
    if (errno || e == s) return -1;
    if (*e == 'K' || *e == 'k') { x <<= 10; e++; } else if (*e == 'M' || *e == 'm') { x <<= 20; e++; } else if (*e == 'G' || *e == 'g') { x <<= 30; e++; }
    if (*e) return -1;
    *v = x; return 0;
}

static int type_ok(uint32_t t) { return t == 0 || t == 2 || t == 6 || t == 11; }

/* Why a vidmem request must not become sysmem, or NULL. */
static const char *unsafe(uint32_t type, uint32_t fl, uint32_t a, uint32_t a2, int persist_ok) {
    if (F(a, A_LOC) != 0) return "location-not-vidmem";
    if (!type_ok(type)) return "type";                                   /* PRIMARY/VIDEO/CURSOR imply ISO: standard_mem.c:110 */
    if (fl & FL_VIRTUAL_ONLY) return "virtual-only-flag";                /* sysmem rejects: system_mem.c:990 */
    if (fl & FL_FIXED) return "fixed-address";                           /* sysmem rejects: system_mem.c:1014 */
    if (fl & FL_PROTECTED) return "protected";                           /* PCI+PROTECTED goes to FB anyway: mem_mgr.c:1766 */
    if (fl & (FL_CIPHER | FL_WPR | FL_SKIP_RES | FL_INTERNAL_INDEX | FL_DEDICATED_PDE | FL_ZCULL_COVG | FL_DEV_RO)) return "special-flag";
    if (fl & FL_BEGIN_END) return "begin-end-range";                     /* FB address range, meaningless for sysmem */
    if ((fl & FL_PERSISTENT) && !persist_ok) return "persistent";
    if (F(a, A_COMPR) == 1) return "compr-required";
    if (F(a, A_COMPR_COVG)) return "compr-covg";
    if (F(a, A_ZCULL)) return "zcull";
    if (F(a, A_RSVD_HEAP)) return "reserved-heap";
    if (F(a, A_FORMAT)) return "not-pitch";
    if (F(a, A_AA)) return "multisample";
    if (F(a, A_PAGE) == 3 && opt_page == 0) return "huge-page";
    if (F(a2, A2_ISO) || F(a2, A2_NISO) || F(a2, A2_CARVEOUT)) return "display";
    if (F(a2, A2_SMMU) == 2) return "smmu";                              /* sysmem rejects: system_mem.c:619 */
    if (F(a2, A2_32BIT)) return "32bit-pointer";                         /* sysmem rejects: system_mem.c:997 */
    if (F(a2, A2_NUMA) || F(a2, A2_SUBHEAP) || F(a2, A2_MEMPROT) || F(a2, A2_LOCALIZED) || F(a2, A2_PHYS_RM) || F(a2, A2_OFFLINE) ||
        F(a2, A2_ZBC) || F(a2, A2_INTERNAL) || F(a2, A2_PROT_USER) || F(a2, A2_PROT_DEV) || F(a2, A2_HUGE))
        return "attr2-special";
    return NULL;
}

static void disable(const char *why) {
    enabled = 0;
    char b[512]; int n = snprintf(b, sizeof b, "rmspill: pid %d: RMSPILL rejected, nothing will be rewritten: %s\n", getpid(), why);
    ssize_t r = write(2, b, n); (void)r;
    if (logfd >= 0) { r = write(logfd, b, n); (void)r; }
}

static int parse_rules(const char *s) {
    char buf[1024], why[256];
    if (strlen(s) >= sizeof buf) { disable("too long"); return -1; }
    strcpy(buf, s);
    char *sv1, *rs = strtok_r(buf, ";", &sv1);
    for (; rs; rs = strtok_r(NULL, ";", &sv1)) {
        while (*rs == ' ') rs++;
        if (!*rs) continue;
        if (nrules == MAXR) { disable("too many rules"); return -1; }
        rule_t *r = &rules[nrules];
        memset(r, 0, sizeof *r);
        int have = 0;
        char *sv2, *kv = strtok_r(rs, ",", &sv2);
        for (; kv; kv = strtok_r(NULL, ",", &sv2)) {
            while (*kv == ' ') kv++;
            char *eq = strchr(kv, '=');
            uint64_t v = 0;
            if (!eq) {
                if (!strcmp(kv, "persist")) { r->persist = 1; continue; }
                snprintf(why, sizeof why, "rule %d: bad token '%s'", nrules + 1, kv); disable(why); return -1;
            }
            *eq = 0;
            if (parse_num(eq + 1, &v)) { snprintf(why, sizeof why, "rule %d: bad number for %s", nrules + 1, kv); disable(why); return -1; }
            if (!strcmp(kv, "flags")) { r->flags = v; have |= 1; }
            else if (!strcmp(kv, "attr")) { r->attr = v; have |= 2; }
            else if (!strcmp(kv, "attr2")) { r->attr2 = v; have |= 4; }
            else if (!strcmp(kv, "type")) r->type = v;
            else if (!strcmp(kv, "min")) r->min = v;
            else if (!strcmp(kv, "max")) r->max = v;
            else if (!strcmp(kv, "skip")) r->skip = v;
            else if (!strcmp(kv, "count")) r->count = v;
            else if (!strcmp(kv, "cap")) r->cap = v;
            else if (!strcmp(kv, "live")) r->livecap = v;
            else { snprintf(why, sizeof why, "rule %d: unknown key '%s'", nrules + 1, kv); disable(why); return -1; }
            if (v > 0xffffffffull && (!strcmp(kv, "flags") || !strcmp(kv, "attr") || !strcmp(kv, "attr2") || !strcmp(kv, "type"))) {
                snprintf(why, sizeof why, "rule %d: %s out of range", nrules + 1, kv); disable(why); return -1;
            }
        }
        if (have != 7) { snprintf(why, sizeof why, "rule %d: flags, attr and attr2 are all required", nrules + 1); disable(why); return -1; }
        const char *u = unsafe(r->type, r->flags, r->attr, r->attr2, r->persist);
        if (u) { snprintf(why, sizeof why, "rule %d: shape is refused (%s)%s", nrules + 1, u, !strcmp(u, "persistent") ? ", add persist to allow" : ""); disable(why); return -1; }
        nrules++;
    }
    if (!nrules) { disable("no rules"); return -1; }
    return 0;
}

static int parse_opts(void) {
    const char *p = getenv("RMSPILL_PAGE"), *c = getenv("RMSPILL_COHERENCY"), *s;
    if (p && *p) {
        if (!strcmp(p, "keep")) opt_page = 0; else if (!strcmp(p, "4k")) opt_page = 1; else if (!strcmp(p, "default")) opt_page = 2;
        else { disable("RMSPILL_PAGE must be keep, 4k or default"); return -1; }
    }
    if (c && *c) {
        if (!strcmp(c, "keep")) opt_coh = -1; else if (!strcmp(c, "uc")) opt_coh = 0; else if (!strcmp(c, "cached")) opt_coh = 1; else if (!strcmp(c, "wc")) opt_coh = 2;
        else { disable("RMSPILL_COHERENCY must be keep, uc, wc or cached"); return -1; }
    }
    if ((s = getenv("RMSPILL_POOL")) && *s && parse_num(s, &opt_pool)) { disable("bad RMSPILL_POOL"); return -1; }
    opt_noretry = (s = getenv("RMSPILL_NORETRY")) && *s && strcmp(s, "0");
    lie_loc = (s = getenv("RMSPILL_LIE_LOC")) && *s && strcmp(s, "0");
    lie_d01 = (s = getenv("RMSPILL_LIE_D01")) && *s && strcmp(s, "0");
    if ((s = getenv("RMSPILL_LIE_OFFSET")) && *s) { if (parse_num(s, &lie_offset_v)) { disable("bad RMSPILL_LIE_OFFSET"); return -1; } lie_offset = 1; }
    if ((s = getenv("RMSPILL_LIE_FORMAT")) && *s) {
        uint64_t v; if (parse_num(s, &v) || v > 0xffffffffull) { disable("bad RMSPILL_LIE_FORMAT"); return -1; }
        lie_format_v = v; lie_format = 1;
    }
    return 0;
}

static void banner(void) {
    line_t l = {.n = 0};
    app(&l, "rmspill: pid %d: %d rule(s), page %s, coherency %s, retry %s, lie loc %d offset %s%llx format %s%x d01 %d\n", getpid(), nrules,
        opt_page == 0 ? "keep" : opt_page == 1 ? "4k" : "default", opt_coh < 0 ? "keep" : opt_coh == 0 ? "uc" : opt_coh == 1 ? "cached" : "wc",
        opt_noretry ? "off" : "on", lie_loc, lie_offset ? "" : "off/", (unsigned long long)lie_offset_v, lie_format ? "" : "off/", lie_format_v, lie_d01);
    app(&l, "rmspill:  pool %llu MiB\n", (unsigned long long)(opt_pool >> 20));
    for (int i = 0; i < nrules; i++) {
        rule_t *r = &rules[i];
        app(&l, "rmspill:  rule %d: type %u flags %08x attr %08x attr2 %08x size %llx..%llx skip %llu count %llu cap %llx%s\n", i + 1, r->type, r->flags, r->attr,
            r->attr2, (unsigned long long)r->min, (unsigned long long)r->max, (unsigned long long)r->skip, (unsigned long long)r->count,
            (unsigned long long)r->cap, r->persist ? " persist" : "");
    }
    emit(2, &l);
    emit(logfd, &l);
}

static void init(void) {
    const char *p = getenv("RMLOG"), *s = getenv("RMSPILL");
    real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    if (p && *p) {
        char n[512]; snprintf(n, sizeof n, "%s.%d", p, getpid());
        logfd = open(n, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    }
    const char *wh = getenv("RMSPILL_WHO"); unsigned long long ws; int wn = 40;
    if (wh && sscanf(wh, "%x,%x,%llx,%d", &who_flags, &who_attr, &ws, &wn) >= 3) { who_size = ws; who_left = wn; }
    if (s && *s) {
        enabled = 1;
        if (parse_opts() == 0 && parse_rules(s) == 0) banner();
    }
}

__attribute__((destructor)) static void fini(void) {
    if (!enabled && !nrules) return;
    line_t l = {.n = 0};
    pthread_mutex_lock(&mu);
    app(&l, "rmspill: pid %d totals: %s, abi-mismatch %llu, live spilled handles %d\n", getpid(), enabled ? "enabled" : "disabled",
        (unsigned long long)badabi, live);
    app(&l, "rmspill:  pool: kept %llu reused %llu, %d blocks (%llu MiB) in it now\n", (unsigned long long)keptn, (unsigned long long)reused, npool,
        (unsigned long long)(poolbytes >> 20));
    for (int i = 0; i < nrules; i++) {
        rule_t *r = &rules[i];
        app(&l, "rmspill:  rule %d: matched %llu skipped %llu refused %llu spilled %llu (%.2f MiB) failed %llu (last st %x) retried %llu freed %llu (%.2f MiB)\n",
            i + 1, (unsigned long long)r->seen, (unsigned long long)r->skipped, (unsigned long long)r->refused, (unsigned long long)r->spilled,
            r->bytes / 1048576.0, (unsigned long long)r->failed, r->lastst, (unsigned long long)r->retried, (unsigned long long)r->freed,
            r->freedbytes / 1048576.0);
    }
    pthread_mutex_unlock(&mu);
    emit(2, &l);
    emit(logfd, &l);
}

/* NV_MEMORY_ALLOCATION_PARAMS, as rmlog.so */
static void mem(const char *tag, uint32_t cls, uint32_t h, const void *p, uint32_t st) {
    lg("%s class %x h %x type %u flags %x %ux%u pitch %u attr %08x attr2 %08x format %x compr %x zcull %x size %llx align %llx ctag %x st %x\n",
       tag, cls, h, w(p, 4), w(p, 8), w(p, 12), w(p, 16), w(p, 20), w(p, 24), w(p, 28), w(p, 32), w(p, 36), w(p, 40),
       (unsigned long long)q(p, 64), (unsigned long long)q(p, 72), w(p, 104), st);
}

/* RMSPILL_WHO: raw stack scan, as the NVIDIA libraries and the PE side cannot be unwound from here */
typedef struct { uint64_t lo, hi, off; char name[48]; } map_t;
static int in_maps(const map_t *m, int n, uint64_t v) { for (int i = 0; i < n; i++) if (v >= m[i].lo && v < m[i].hi) return i; return -1; }
static void who_scan(char side, uint64_t from, uint64_t to, const map_t *m, int n) {
    line_t l = {.n = 0}; int k = 0;
    app(&l, "who %c", side);
    for (uint64_t p = from & ~7ull; p + 8 <= to && k < 160; p += 8) {
        uint64_t v = *(volatile uint64_t *)p; int i = in_maps(m, n, v);
        if (i < 0) continue;
        if (l.n > 680) { app(&l, "\n"); emit(logfd, &l); l.n = 0; app(&l, "who %c", side); }
        app(&l, " %s+%llx", m[i].name, (unsigned long long)(v - m[i].lo + m[i].off)); k++;
    }
    app(&l, "\n"); emit(logfd, &l);
}
static void who(void) {
    static map_t ex[2048]; static pthread_mutex_t wm = PTHREAD_MUTEX_INITIALIZER;
    uint64_t here = (uint64_t)__builtin_frame_address(0), top = 0, base = 0, limit = 0; int n = 0;
    pthread_mutex_lock(&wm);
    FILE *f = fopen("/proc/self/maps", "re"); char b[640];
    while (f && fgets(b, sizeof b, f)) {
        unsigned long long lo, hi, off; char pr[8]; int at = 0;
        if (sscanf(b, "%llx-%llx %7s %llx %*s %*s %n", &lo, &hi, pr, &off, &at) < 4) continue;
        if (here >= lo && here < hi) top = hi;
        if (pr[2] != 'x' || n == 2048) continue;
        char *e = at ? b + at : b + strlen(b); e[strcspn(e, "\n")] = 0;
        char *sl = strrchr(e, '/');
        ex[n].lo = lo; ex[n].hi = hi; ex[n].off = off;
        if (*e) snprintf(ex[n].name, sizeof ex[n].name, "%s", sl ? sl + 1 : e); else { snprintf(ex[n].name, sizeof ex[n].name, "anon@%llx", lo); ex[n].off = 0; }
        n++;
    }
    if (f) fclose(f);
    lg("who tid %d t %llu\n", (int)gettid(), (unsigned long long)(now_us() / 1000));
    if (top) who_scan('u', here, top, ex, n);
    uint64_t gs = 0; syscall(SYS_arch_prctl, 0x1004 /* ARCH_GET_GS */, &gs);
    if (gs) { base = *(uint64_t *)(gs + 8); limit = *(uint64_t *)(gs + 16); }
    uint64_t sp = 0;                                         /* the Windows stack pointer Wine saved on entry: the last word that points there */
    for (uint64_t p = here & ~7ull; gs && top && p + 8 <= top; p += 8) { uint64_t v = *(volatile uint64_t *)p; if (v >= limit && v < base) sp = v; }
    if (sp) who_scan('w', sp, sp + 24576 < base ? sp + 24576 : base, ex, n);
    pthread_mutex_unlock(&wm);
}

/* Decide a fn 2 request: returns rule index to spill with, or -1. Takes and releases mu. */
static int decide(const void *arg, unsigned sz) {
    uint32_t type = w(arg, O_TYPE), fl = w(arg, O_FLAGS), a = w(arg, O_ATTR), a2 = w(arg, O_ATTR2);
    uint64_t size = q(arg, O_SIZE);
    int ri = -1;
    for (int i = 0; i < nrules; i++) {
        rule_t *r = &rules[i];
        if (r->type == type && r->flags == fl && r->attr == a && r->attr2 == a2 && size >= r->min && (!r->max || size <= r->max)) { ri = i; break; }
    }
    if (ri < 0) return -1;
    rule_t *r = &rules[ri];
    const char *why = NULL;
    if (sz != OS32_SIZE) why = "abi-size";
    else if (w(arg, O_HVAS) != 0) why = "hvaspace";                  /* sysmem rejects: system_mem.c:1004 */
    else if (w(arg, O_IVC) & 0xffff) why = "ivc-heap";
    else why = unsafe(type, fl, a, a2, r->persist);
    pthread_mutex_lock(&mu);
    r->seen++;
    if (why) {
        r->refused++; if (sz != OS32_SIZE) badabi++;
        pthread_mutex_unlock(&mu);
        lg("refuse rule %d h %x size %llx flags %08x attr %08x attr2 %08x: %s\n", ri + 1, w(arg, O_HMEM), (unsigned long long)size, fl, a, a2, why);
        return -1;
    }
    const char *pass = NULL;
    if (r->seen <= r->skip) pass = "skip";
    else if (r->count && r->spilled + r->inflight >= r->count) pass = "count";
    else if (r->cap && r->bytes + r->reserved + size > r->cap) pass = "cap";
    else if (r->livecap && r->bytes - r->freedbytes + r->reserved + size > r->livecap) pass = "live";
    if (pass) {
        r->skipped++;
        pthread_mutex_unlock(&mu);
        lg("spill-pass rule %d h %x size %llx: %s\n", ri + 1, w(arg, O_HMEM), (unsigned long long)size, pass);
        return -1;
    }
    r->reserved += size; r->inflight++;
    pthread_mutex_unlock(&mu);
    return ri;
}

static void rewrite(void *arg) {
    uint32_t a = w(arg, O_ATTR), a2 = w(arg, O_ATTR2), fl = w(arg, O_FLAGS);
    a = SET(a, A_LOC, 1);                                   /* PCI selects NV01_MEMORY_SYSTEM: rmapi_deprecated_vidheapctrl.c:139-142 */
    if (F(a, A_COMPR) == 2 || F(a, A_COMPR) == 3) a = SET(a, A_COMPR, 0);  /* no compression in sysmem; REQUIRED is refused earlier */
    if (opt_page == 1) { a = SET(a, A_PAGE, 1); a2 = SET(a2, A2_HUGE, 0); }          /* 4KB: mem_mgr.c:1959 */
    else if (opt_page == 2) { a = SET(a, A_PAGE, 0); a2 = SET(a2, A2_HUGE, 0); }     /* DEFAULT enables the page size retry: system_mem.c:347 */
    /* keep: BIG on sysmem is valid on UNIX, mem_mgr.c:1689 and system_mem.c:634; keeps the 64K map the driver asks for */
    if (opt_coh >= 0) a = SET(a, A_COH, opt_coh);           /* CPU cache attrib from COHERENCY: mem.c:1097-1110 */
    fl &= ~FL_PERSISTENT;                                    /* vidmem-only (PMA persistent, preserve on suspend): video_mem.c:216,1355 */
    pw(arg, O_ATTR, a); pw(arg, O_ATTR2, a2); pw(arg, O_FLAGS, fl);
}

static void heapline(const char *tag, const void *arg, int out, uint64_t t0) {
    uint32_t fn = w(arg, O_FN);
    int a = fn == 2 || fn == 14;
    unsigned oa = a ? 56 : 64, of = a ? 60 : 72, oc = a ? 64 : 76, oz = a ? 68 : 80, ow = a ? 76 : 68, oh = a ? 80 : 56;
    if (!out)
        lg("%s fn %u type %u flags %08x %ux%u attr %08x attr2 %08x format %x compr %x size %llx align %llx ctag %x\n", tag, fn, w(arg, 48), w(arg, 52),
           w(arg, ow), w(arg, oh), w(arg, oa), w(arg, 144), w(arg, of), w(arg, oc), (unsigned long long)q(arg, 88), (unsigned long long)q(arg, 96), w(arg, 148));
    else
        lg("%s fn %u type %u flags %08x %ux%u attr %08x attr2 %08x format %x compr %x zcull %x size %llx off %llx ctag %x h %x st %x us %llu t %llu\n", tag, fn, w(arg, 48),
           w(arg, 52), w(arg, ow), w(arg, oh), w(arg, oa), w(arg, 144), w(arg, of), w(arg, oc), w(arg, oz), (unsigned long long)q(arg, 88),
           (unsigned long long)q(arg, 104), w(arg, 148), w(arg, 44), w(arg, 20), (unsigned long long)(now_us() - t0), (unsigned long long)(now_us() / 1000));
}

/* NVOS00 and NVOS55, issued on the caller's own descriptor (the client belongs to it) */
static uint32_t rm_free(int fd, uint32_t c, uint32_t parent, uint32_t h) {
    uint32_t p[4] = {c, parent, h, 0};
    return real_ioctl(fd, _IOWR('F', 0x29, uint32_t[4]), p) ? ~0u : p[3];
}
static uint32_t rm_dup(int fd, uint32_t c, uint32_t parent, uint32_t to, uint32_t from) {
    uint32_t p[7] = {c, parent, to, c, from, 0, 0};
    return real_ioctl(fd, _IOWR('F', 0x34, uint32_t[7]), p) ? ~0u : p[6];
}

/* Same request apart from the handle it wants: everything RM reads up to and including attr2. */
static int same_ask(const unsigned char *a, const unsigned char *b) {
    return !memcmp(a, b, O_HMEM) && !memcmp(a + O_HMEM + 4, b + O_HMEM + 4, OS32_SIZE - O_HMEM - 4);
}

/* Answer the rewritten request in arg from the pool. 1: done, arg holds the reply. */
static int reuse(int fd, void *arg) {
    if (!opt_pool || !(w(arg, O_FLAGS) & 0x4000) || !w(arg, O_HMEM)) return 0;      /* MEMORY_HANDLE_PROVIDED */
    uint64_t t0 = now_us();
    kept_t k; int hit = 0;
    pthread_mutex_lock(&mu);
    for (int i = npool - 1; i >= 0; i--)
        if (pool[i].c == w(arg, O_HROOT) && pool[i].parent == w(arg, O_HPARENT) && same_ask(pool[i].ask, arg)) {
            k = pool[i]; pool[i] = pool[--npool]; poolbytes -= k.sz; hit = 1; break;
        }
    pthread_mutex_unlock(&mu);
    if (!hit) return 0;
    uint32_t h = w(arg, O_HMEM), st = rm_dup(fd, k.c, k.parent, h, k.h), fst = rm_free(fd, k.c, k.parent, k.h);
    if (st) { lg("spill-reuse-fail c %x h %x from %x st %x free %x\n", k.c, h, k.h, st, fst); return 0; }
    memcpy(arg, k.reply, OS32_SIZE);
    pw(arg, O_HMEM, h);
    __atomic_fetch_add(&reused, 1, __ATOMIC_RELAXED);
    lg("spill-reuse c %x h %x from %x size %llx free %x us %llu t %llu\n", k.c, h, k.h, (unsigned long long)k.sz, fst, (unsigned long long)(now_us() - t0),
       (unsigned long long)(now_us() / 1000));
    return 1;
}

/* Before a tracked block is freed: hold it with a handle of the pool's own. Returns that handle, or 0. */
static uint32_t keep(int fd, uint32_t c, uint32_t h, kept_t *k) {
    if (!opt_pool) return 0;
    uint64_t t0 = now_us();
    pthread_mutex_lock(&mu);
    int i = ht_find(c, h), ok = i >= 0 && ht[i].io && npool < POOLMAX && poolbytes + ht[i].sz <= opt_pool;
    if (ok) {
        memcpy(k->ask, ht[i].io, OS32_SIZE); memcpy(k->reply, ht[i].io + OS32_SIZE, OS32_SIZE);
        k->c = c; k->parent = w(k->ask, O_HPARENT); k->rule = ht[i].rule; k->sz = ht[i].sz;
        k->h = 0x9e000000u | (++poolseq & 0xffffff);
        poolbytes += k->sz;                                  /* taken now, so that two frees cannot pass the limit together */
    }
    pthread_mutex_unlock(&mu);
    if (!ok) return 0;
    uint32_t st = rm_dup(fd, c, k->parent, k->h, h);
    lg("spill-keep c %x h %x as %x st %x us %llu t %llu\n", c, h, k->h, st, (unsigned long long)(now_us() - t0), (unsigned long long)(now_us() / 1000));
    if (st) { pthread_mutex_lock(&mu); poolbytes -= k->sz; pthread_mutex_unlock(&mu); return 0; }
    return k->h;
}

static int heap(int fd, unsigned long req, void *arg, unsigned sz) {
    uint32_t fn = w(arg, O_FN);
    int a = fn == 2 || fn == 14, t = fn == 6, r;
    static int abi_logged;
    if (fn == 2 && !__atomic_exchange_n(&abi_logged, 1, __ATOMIC_RELAXED)) lg("abi vid-heap-control ioctl size %u, rewrite needs %u\n", sz, OS32_SIZE);
    if (a || t) heapline("heap-in ", arg, 0, 0);
    if (who_left && fn == 2 && w(arg, O_FLAGS) == who_flags && w(arg, O_ATTR) == who_attr && q(arg, O_SIZE) == who_size &&
        __atomic_add_fetch(&who_seen, 1, __ATOMIC_RELAXED) > 2000) { who_left--; who(); }
    int ri = (enabled && fn == 2) ? decide(arg, sz) : -1;
    uint64_t t0 = now_us();
    if (ri < 0) {
        r = real_ioctl(fd, req, arg);
        if (a || t) heapline("heap-out", arg, 1, t0);
        else lg("heap fn %u h %x st %x\n", fn, w(arg, 44), w(arg, 20));
        if (a && r == 0 && w(arg, O_STATUS) == 0 && live) {     /* a new object owns this handle now */
            pthread_mutex_lock(&mu); ht_del(w(arg, O_HROOT), w(arg, O_HMEM), NULL); pthread_mutex_unlock(&mu);
        }
        return r;
    }
    rule_t *rl = &rules[ri];
    unsigned char orig[OS32_SIZE];
    memcpy(orig, arg, OS32_SIZE);
    uint64_t want = q(arg, O_SIZE);
    rewrite(arg);
    lg("spill rule %d c %x h %x size %llx align %llx type %u flags %08x -> %08x attr %08x -> %08x attr2 %08x -> %08x\n", ri + 1, w(arg, O_HROOT),
       w(arg, O_HMEM), (unsigned long long)want, (unsigned long long)q(arg, O_ALIGN), w(arg, O_TYPE), w(orig, O_FLAGS), w(arg, O_FLAGS), w(orig, O_ATTR),
       w(arg, O_ATTR), w(orig, O_ATTR2), w(arg, O_ATTR2));
    int e = 0;
    unsigned char *io = opt_pool ? malloc(2 * OS32_SIZE) : NULL;
    if (io) memcpy(io, arg, OS32_SIZE);
    t0 = now_us();
    int again = reuse(fd, arg);
    r = again ? 0 : real_ioctl(fd, req, arg);
    if (r < 0) e = errno;
    uint32_t st = w(arg, O_STATUS);
    if (io) memcpy(io + OS32_SIZE, arg, OS32_SIZE);
    heapline("heap-out", arg, 1, t0);
    if (r != 0 || st != 0) {
        pthread_mutex_lock(&mu);
        free(io);
        rl->reserved -= want; rl->inflight--; rl->failed++; rl->lastst = r ? 0x80000000u | (uint32_t)e : st;
        pthread_mutex_unlock(&mu);
        lg("spill-fail rule %d h %x size %llx ret %d errno %d st %x\n", ri + 1, w(orig, O_HMEM), (unsigned long long)want, r, e, st);
        if (opt_noretry) { if (r < 0) errno = e; return r; }
        memcpy(arg, orig, OS32_SIZE);
        t0 = now_us();
        r = real_ioctl(fd, req, arg);
        pthread_mutex_lock(&mu); rl->retried++; pthread_mutex_unlock(&mu);
        heapline("heap-out", arg, 1, t0);
        lg("spill-retry rule %d h %x as vidmem: ret %d st %x\n", ri + 1, w(arg, O_HMEM), r, w(arg, O_STATUS));
        return r;
    }
    uint32_t c = w(arg, O_HROOT), h = w(arg, O_HMEM);
    uint64_t got = q(arg, O_SIZE);
    pthread_mutex_lock(&mu);
    rl->reserved -= want; rl->inflight--; rl->spilled++; rl->bytes += got;
    ht_del(c, h, NULL);
    ht_put(c, h, got, ri, io);
    uint64_t total = rl->bytes;
    pthread_mutex_unlock(&mu);
    uint32_t ra = w(arg, O_ATTR), ra2 = w(arg, O_ATTR2), rf = w(arg, O_FORMAT);
    uint64_t ro = q(arg, O_OFFSET);
    line_t l = {.n = 0};
    app(&l, "spill-out rule %d c %x h %x size %llx limit %llx attr %08x attr2 %08x format %x compr %x off %llx total %.2f MiB", ri + 1, c, h,
        (unsigned long long)got, (unsigned long long)q(arg, O_LIMIT), ra, ra2, rf, w(arg, O_COMPR), (unsigned long long)ro, total / 1048576.0);
    if (lie_loc) { pw(arg, O_ATTR, SET(ra, A_LOC, 0)); app(&l, " | told attr %08x", w(arg, O_ATTR)); }
    if (lie_offset) { pq(arg, O_OFFSET, lie_offset_v); app(&l, " | told off %llx", (unsigned long long)lie_offset_v); }
    if (lie_format) { pw(arg, O_FORMAT, lie_format_v); app(&l, " | told format %x", lie_format_v); }
    app(&l, "\n");
    emit(logfd, &l);
    return r;
}

int ioctl(int fd, unsigned long req, ...) {
    va_list ap; void *arg; int r;
    va_start(ap, req); arg = va_arg(ap, void *); va_end(ap);
    pthread_once(&once, init);
    if ((logfd < 0 && !enabled) || _IOC_TYPE(req) != 'F' || !arg) return real_ioctl(fd, req, arg);
    unsigned nr = _IOC_NR(req), sz = _IOC_SIZE(req);
    if (nr == 0x2b && (sz == 32 || sz == 48)) {                    /* NV_ESC_RM_ALLOC: NVOS21 / NVOS64 */
        uint32_t cls = w(arg, 12); void *pp = (void *)q(arg, 16); uint32_t psz = w(arg, sz == 32 ? 24 : 32);
        int ismem = (cls == 0x40 || cls == 0x3e || cls == 0x70) && pp && psz >= 128;
        if (ismem) mem("alloc-in ", cls, w(arg, 8), pp, 0);
        r = real_ioctl(fd, req, arg);
        uint32_t st = w(arg, sz == 32 ? 28 : 40);
        if (ismem) mem("alloc-out", cls, w(arg, 8), pp, st);
        else lg("alloc class %x h %x parent %x st %x\n", cls, w(arg, 8), w(arg, 4), st);
        if (r == 0 && st == 0 && live) { pthread_mutex_lock(&mu); ht_del(w(arg, 0), w(arg, 8), NULL); pthread_mutex_unlock(&mu); }
        return r;
    }
    if (nr == 0x4a && sz >= 160) return heap(fd, req, arg, sz);   /* NV_ESC_RM_VID_HEAP_CONTROL */
    if (nr == 0x57 && sz >= 56) {                                  /* NV_ESC_RM_MAP_MEMORY_DMA: NVOS46 */
        uint32_t fl = w(arg, 32), ko = w(arg, 40); uint64_t off = q(arg, 16), len = q(arg, 24), t0 = now_us();
        r = real_ioctl(fd, req, arg);
        uint64_t t1 = now_us();
        int sp = 0;
        if (live) { pthread_mutex_lock(&mu); sp = ht_find(w(arg, 0), w(arg, 12)) >= 0; pthread_mutex_unlock(&mu); }
        lg("mapdma hDma %x hMem %x off %llx len %llx flags %08x flags2 %x kind %x va %llx st %x%s us %llu t %llu\n", w(arg, 8), w(arg, 12), (unsigned long long)off,
           (unsigned long long)len, fl, w(arg, 36), ko, (unsigned long long)q(arg, 48), w(arg, 56), sp ? " spilled" : "",
           (unsigned long long)(t1 - t0), (unsigned long long)(t1 / 1000));
        return r;
    }
    if (nr == 0x4e && sz == 56) {                                  /* NV_ESC_RM_MAP_MEMORY: nv_ioctl_nvos33_parameters_with_fd */
        uint64_t off = q(arg, 16), len = q(arg, 24); uint32_t fl = w(arg, 44);
        r = real_ioctl(fd, req, arg);
        int sp = 0;
        if (live) { pthread_mutex_lock(&mu); sp = ht_find(w(arg, 0), w(arg, 8)) >= 0; pthread_mutex_unlock(&mu); }
        lg("mapmem c %x dev %x h %x off %llx len %llx flags %08x st %x%s\n", w(arg, 0), w(arg, 4), w(arg, 8), (unsigned long long)off,
           (unsigned long long)len, fl, w(arg, 40), sp ? " spilled" : "");
        return r;
    }
    if (nr == 0x29 && sz == 16) {                                  /* NV_ESC_RM_FREE: NVOS00 */
        uint32_t c = w(arg, 0), h = w(arg, 8);
        kept_t k; uint32_t kh = live && h != c ? keep(fd, c, h, &k) : 0;
        uint64_t t0 = now_us();
        r = real_ioctl(fd, req, arg);
        lg("free c %x h %x st %x us %llu t %llu\n", c, h, w(arg, 12), (unsigned long long)(now_us() - t0), (unsigned long long)(now_us() / 1000));
        int gone = r == 0 && w(arg, 12) == 0, drop = 0;
        if (npool || kh) {
            pthread_mutex_lock(&mu);
            if (gone) for (int i = 0; i < npool;) {              /* a freed client or device takes its kept blocks with it */
                if (pool[i].c == c && (h == c || pool[i].parent == h)) { poolbytes -= pool[i].sz; pool[i] = pool[--npool]; } else i++;
            }
            if (kh && gone && npool < POOLMAX) { pool[npool++] = k; keptn++; } else if (kh) { poolbytes -= k.sz; drop = 1; }
            pthread_mutex_unlock(&mu);
            if (drop) rm_free(fd, c, k.parent, kh);
        }
        if (r == 0 && w(arg, 12) == 0 && live) {
            uint64_t fsz = 0; int ri, n = 0;
            pthread_mutex_lock(&mu);
            if (h == c) {                                          /* freeing a client frees its handles */
                for (int i = 0; i < HT; i++) if (ht[i].c == c) { rules[ht[i].rule].freed++; rules[ht[i].rule].freedbytes += ht[i].sz; fsz += ht[i].sz; free(ht[i].io); ht[i].io = NULL; ht[i].c = ht[i].h = TOMB; live--; n++; }
            } else if ((ri = ht_del(c, h, &fsz)) >= 0) { rules[ri].freed++; rules[ri].freedbytes += fsz; n = 1; }
            int lv = live;
            pthread_mutex_unlock(&mu);
            if (n) lg("spill-free c %x h %x handles %d size %llx live %d\n", c, h, n, (unsigned long long)fsz, lv);
        }
        return r;
    }
    if (nr == 0x2a && sz == 32) {                                  /* NV_ESC_RM_CONTROL: NVOS54 */
        uint32_t cmd = w(arg, 8); void *pp = (void *)q(arg, 16); uint32_t psz = w(arg, 24);
        uint32_t fam = cmd >> 8;
        int want = fam == 0x909601 || fam == 0x208012 || fam == 0x208013 || fam == 0x20800a || fam == 0x800a || fam == 0x4100 || fam == 0x208020;
        r = real_ioctl(fd, req, arg);
        if (want) {
            line_t l = {.n = 0};
            app(&l, "ctrl obj %x cmd %08x size %u st %x :", w(arg, 4), cmd, psz, w(arg, 28));
            for (unsigned i = 0; pp && i + 4 <= psz && i < 64; i += 4) app(&l, " %08x", w(pp, i));
            app(&l, "\n");
            emit(logfd, &l);
        } else lg("ctrl obj %x cmd %08x st %x\n", w(arg, 4), cmd, w(arg, 28));
        /* NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE {hObject, mapFlags, addrSpaceType}: ctrl0000client.h:56-69 */
        if (cmd == 0xd01 && pp && psz == 12 && r == 0 && w(arg, 28) == 0 && live) {
            int sp;
            pthread_mutex_lock(&mu); sp = ht_find(w(arg, 0), w(pp, 0)) >= 0; pthread_mutex_unlock(&mu);
            if (sp) {
                uint32_t ans = w(pp, 8);
                if (lie_d01 && ans == 1) pw(pp, 8, 2);
                lg("spill-d01 h %x mapFlags %x answer %u%s\n", w(pp, 0), w(pp, 4), ans, lie_d01 && ans == 1 ? " told 2" : "");
            }
        }
        return r;
    }
    return real_ioctl(fd, req, arg);
}
