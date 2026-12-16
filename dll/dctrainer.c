// dctrainer.dll - injected into deadcells.exe (x86, HashLink JIT).
// Finds HashLink types by name in memory, hooks the hero's fixedUpdate (vtable slot)
// and runs commands received on the named pipe \\.\pipe\dctrainer on the game thread.
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define VERSION "1.2.0"
#define PIPE_NAME L"\\\\.\\pipe\\dctrainer-v4"

// ---------- HashLink runtime (32-bit) ----------
typedef struct hl_type hl_type;
typedef struct { hl_type *t; int pad; union { uint8_t b; int i; double d; void *p; } v; } vdynamic;
typedef struct { hl_type *t; void *fun; int hasValue; void *value; } vclosure;

static int       (*hl_hash_utf8)(const char *);
static void     *(*hl_dyn_getp)(void *, int, hl_type *);
static int       (*hl_dyn_geti)(void *, int, hl_type *);
static void      (*hl_dyn_setp)(void *, int, hl_type *, void *);
static void      (*hl_dyn_seti)(void *, int, hl_type *, int);
static void     *(*hl_alloc_obj)(hl_type *);
static vdynamic *(*hl_alloc_dynamic)(hl_type *);
static void     *(*hl_alloc_bytes)(int);
static vdynamic *(*hl_dyn_call_safe)(vclosure *, vdynamic **, int, uint8_t *);
static uint16_t *(*hl_to_string)(vdynamic *);
static void *(*hl_exception_stack)(void);
static hl_type *T_dyn, *T_i32, *T_bool, *T_bytes;

// layout hl_type (x86): kind@0 obj@4 vobj_proto@8
// layout hl_type_obj:   nfields@0 nproto@4 nbindings@8 name@12 super@16 fields@20 proto@24 bindings@28 global_value@32
#define HOBJ 11
#define TOBJ(t)     (*(uint8_t **)((uint8_t *)(t) + 4))
#define VOBJ(t)     (*(void ***)((uint8_t *)(t) + 8))
#define OBJ_NAME(o) (*(uint16_t **)((o) + 12))
#define OBJ_GLOBAL(o) (*(void ***)((o) + 32))

enum { T_HERO, T_GAME, T_ITEM, T_DROP, T_ITEMGEN, T_STRING, T_COUNT };
static const char *TNAMES[T_COUNT] = {"en.Hero", "pr.Game", "tool.InventItem", "en.inter.ItemDrop", "level.ItemGen", "String"};
static hl_type *g_types[T_COUNT];

static char g_status[256] = "starting";
static int  g_ready;
static int g_pidx = -1;
#define MAXH 16
static void *g_htype[MAXH], *g_horig[MAXH];
static volatile LONG g_nh;

// ---------- log ----------
static FILE *g_log;
static void logf_(const char *fmt, ...) {
    if (!g_log) return;
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log); fflush(g_log);
}

// ---------- memory scan (safe reads through ReadProcessMemory) ----------
typedef void (*scan_cb)(uintptr_t base, const uint8_t *buf, size_t len, void *ctx);

static void scan_memory(scan_cb cb, void *ctx) {
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t a = (uintptr_t)si.lpMinimumApplicationAddress, end = (uintptr_t)si.lpMaximumApplicationAddress;
    const size_t CH = 4 << 20;
    uint8_t *buf = VirtualAlloc(NULL, CH + 64, MEM_COMMIT, PAGE_READWRITE);
    MEMORY_BASIC_INFORMATION mi;
    while (a < end && VirtualQuery((void *)a, &mi, sizeof mi)) {
        uintptr_t rb = (uintptr_t)mi.BaseAddress, rs = mi.RegionSize;
        if (mi.State == MEM_COMMIT && mi.Type == MEM_PRIVATE && !(mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
            (mi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READWRITE))) {
            for (uintptr_t o = 0; o < rs; o += CH) {
                size_t n = rs - o < CH ? rs - o : CH; SIZE_T got = 0;
                if (ReadProcessMemory(GetCurrentProcess(), (void *)(rb + o), buf, n, &got) && got)
                    cb(rb + o, buf, got, ctx);
            }
        }
        a = rb + rs;
    }
    VirtualFree(buf, 0, MEM_RELEASE);
}

static int safe_read(const void *p, void *out, size_t n) {
    SIZE_T got = 0;
    return p && ReadProcessMemory(GetCurrentProcess(), p, out, n, &got) && got == n;
}

#define MAXC 256
typedef struct { uintptr_t addr[T_COUNT][MAXC]; int n[T_COUNT]; } cands_t;

static uint16_t g_wnames[T_COUNT][32];
static int      g_wlen[T_COUNT];

static void cb_names(uintptr_t base, const uint8_t *b, size_t len, void *ctx) {
    cands_t *c = ctx;
    for (size_t i = 0; i + 2 <= len; i += 2) {
        uint16_t ch = *(const uint16_t *)(b + i);
        for (int t = 0; t < T_COUNT; t++) {
            if (ch != g_wnames[t][0]) continue;
            size_t bytes = (g_wlen[t] + 1) * 2;
            if (i + bytes > len || memcmp(b + i, g_wnames[t], bytes)) continue;
            if (c->n[t] < MAXC) c->addr[t][c->n[t]++] = base + i;
        }
    }
}

// generic pointer scan: finds dwords equal to any value in `vals`
typedef struct { uintptr_t *vals; int nvals; uintptr_t lo, hi; void (*hit)(uintptr_t loc, int idx, void *u); void *u; } pscan_t;

static void cb_ptr(uintptr_t base, const uint8_t *b, size_t len, void *ctx) {
    pscan_t *p = ctx;
    const uint32_t *d = (const uint32_t *)b;
    size_t n = len / 4;
    for (size_t i = 0; i < n; i++) {
        uint32_t v = d[i];
        if (v < p->lo || v > p->hi) continue;
        for (int k = 0; k < p->nvals; k++)
            if (v == p->vals[k]) p->hit(base + i * 4, k, p->u);
    }
}

typedef struct { uintptr_t vals[T_COUNT * MAXC]; int tid[T_COUNT * MAXC]; int n; uintptr_t found[T_COUNT * MAXC]; int nf; int ftid[T_COUNT * MAXC]; } stage_t;

static void hit_tobj(uintptr_t loc, int idx, void *u) {
    stage_t *s = u; uintptr_t tobj = loc - 12; int32_t h[3];
    if (!safe_read((void *)tobj, h, 12)) return;
    if (h[0] < 0 || h[0] > 5000 || h[1] < 0 || h[1] > 5000 || h[2] < 0 || h[2] > 5000) return;
    if (s->nf < T_COUNT * MAXC) { s->found[s->nf] = tobj; s->ftid[s->nf++] = s->tid[idx]; }
}

static void hit_type(uintptr_t loc, int idx, void *u) {
    stage_t *s = u; uintptr_t t = loc - 4; int32_t kind;
    if (!safe_read((void *)t, &kind, 4) || kind != HOBJ) return;
    int tid = s->tid[idx];
    if (!g_types[tid]) g_types[tid] = (hl_type *)t;
}

static void bounds(uintptr_t *v, int n, uintptr_t *lo, uintptr_t *hi) {
    *lo = ~(uintptr_t)0; *hi = 0;
    for (int i = 0; i < n; i++) { if (v[i] < *lo) *lo = v[i]; if (v[i] > *hi) *hi = v[i]; }
}

static int find_types(void) {
    for (int t = 0; t < T_COUNT; t++) {
        g_wlen[t] = (int)strlen(TNAMES[t]);
        for (int i = 0; i <= g_wlen[t]; i++) g_wnames[t][i] = (uint16_t)TNAMES[t][i];
    }
    static cands_t c; memset(&c, 0, sizeof c);
    scan_memory(cb_names, &c);

    static stage_t s; memset(&s, 0, sizeof s);
    for (int t = 0; t < T_COUNT; t++)
        for (int i = 0; i < c.n[t]; i++) { s.vals[s.n] = c.addr[t][i]; s.tid[s.n++] = t; }
    if (!s.n) return 0;
    pscan_t p = {s.vals, s.n, 0, 0, hit_tobj, &s};
    bounds(s.vals, s.n, &p.lo, &p.hi);
    scan_memory(cb_ptr, &p);
    logf_("names=%d tobj-candidates=%d", s.n, s.nf);
    if (!s.nf) return 0;

    // stage 3: the hl_type that points to each hl_type_obj
    memcpy(s.vals, s.found, sizeof(uintptr_t) * s.nf); memcpy(s.tid, s.ftid, sizeof(int) * s.nf); s.n = s.nf;
    p = (pscan_t){s.vals, s.n, 0, 0, hit_type, &s};
    bounds(s.vals, s.n, &p.lo, &p.hi);
    scan_memory(cb_ptr, &p);
    for (int t = 0; t < T_COUNT; t++) {
        logf_("type %s = %p", TNAMES[t], (void *)g_types[t]);
        if (!g_types[t]) return 0;
    }
    return 1;
}

// ---------- HL helpers (game thread only) ----------
static char g_err[512];
#define FAIL(...) do { snprintf(g_err, sizeof g_err, __VA_ARGS__); return 0; } while (0)

static int  H(const char *s) { return hl_hash_utf8(s); }
static void *getp(void *o, const char *f) { return o ? hl_dyn_getp(o, H(f), T_dyn) : NULL; }
static int   geti(void *o, const char *f) { return hl_dyn_geti(o, H(f), T_i32); }
static vdynamic *bi(int v)  { vdynamic *d = hl_alloc_dynamic(T_i32); d->v.i = v; return d; }
static vdynamic *bb(int v)  { vdynamic *d = hl_alloc_dynamic(T_bool); d->v.b = (uint8_t)v; return d; }
static int safe_read(const void *p, void *out, size_t n);
static void *class_obj(int tid) {
    uint8_t *to; void **gv; void *o = NULL;
    if (!safe_read((uint8_t *)g_types[tid] + 4, &to, 4) || !safe_read(to + 32, &gv, 4) || !safe_read(gv, &o, 4)) return NULL;
    return o;
}

static void *mkstr(const char *utf8) {
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0); // includes NUL
    uint16_t *w = hl_alloc_bytes(n * 2);
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, (wchar_t *)w, n);
    void *s = hl_alloc_obj(g_types[T_STRING]);
    hl_dyn_setp(s, H("bytes"), T_bytes, w);
    hl_dyn_seti(s, H("length"), T_i32, n - 1);
    return s;
}

// calls a closure; returns 1 on success. *ret receives the raw return value.
static int callc(vclosure *c, const char *what, vdynamic **a, int n, vdynamic **ret) {
    if (!c) FAIL("function %s not found", what);
    uint8_t exc = 0;
    vdynamic *r = hl_dyn_call_safe(c, a, n, &exc);
    if (exc) {
        char m[400] = "?"; uint16_t *u = r ? hl_to_string(r) : NULL;
        if (u) WideCharToMultiByte(CP_UTF8, 0, (wchar_t *)u, -1, m, sizeof m, NULL, NULL);
        logf_("exception in %s: %s", what, m);
        uint8_t *st = hl_exception_stack();
        int sz = st ? *(int *)(st + 8) : 0;
        for (int i = 0; i < sz && i < 25; i++) {
            uint16_t *f = ((uint16_t **)(st + 16))[i]; char l[300] = "";
            if (f) WideCharToMultiByte(CP_UTF8, 0, (wchar_t *)f, -1, l, sizeof l, NULL, NULL);
            logf_("  at %s", l);
        }
        FAIL("game exception in %s: %s", what, m);
    }
    if (ret) *ret = r;
    return 1;
}
#define CALLM(obj, m, ret, ...) ({ vdynamic *_a[] = {__VA_ARGS__}; callc(getp(obj, m), m, _a, sizeof _a / sizeof *_a, ret); })
#define CALL0(obj, m, ret) callc(getp(obj, m), m, NULL, 0, ret)
// a constructor read from the class object is bound to that class object: rebind it to the new instance
static int construct(int tid, void *obj, const char *what, vdynamic **a, int n) {
    vclosure *c = getp(class_obj(tid), "__constructor__");
    if (!c) FAIL("constructor %s not found", what);
    vclosure b = *c; b.hasValue = 1; b.value = obj;
    return callc(&b, what, a, n, NULL);
}
static int rbool(vdynamic *r) { return r && r->v.b; }

typedef struct { void *game, *user, *hero, *level; } ctx_t;

static int get_ctx(ctx_t *c, void *self) {
    void *cls = class_obj(T_GAME);
    c->game = getp(cls, "ME");
    if (!c->game) FAIL("game not started");
    c->user = getp(c->game, "user");
    c->hero = self ? self : getp(c->game, "hero");
    c->level = getp(c->hero, "_level");
    if (!c->user || !c->hero || !c->level) FAIL("no active hero/level (start a run)");
    return 1;
}

static void *new_item(const char *id, int level) {
    vdynamic *r;
    vdynamic *a[] = {mkstr(id), level > 0 ? bi(level) : NULL};
    if (!callc(getp(class_obj(T_ITEM), "fromItem"), "fromItem", a, 2, &r)) return NULL;
    if (!r) { snprintf(g_err, sizeof g_err, "invalid item: %s", id); return NULL; }
    return r;
}

// ---------- commands ----------
static char *g_out; static size_t g_outcap;
static void outf(const char *fmt, ...) {
    size_t l = strlen(g_out);
    va_list ap; va_start(ap, fmt); vsnprintf(g_out + l, g_outcap - l, fmt, ap); va_end(ap);
}

// UNLOCKED id,id,... -> ids unlocked in the save
static int cmd_unlocked(void *self, char *args) {
    ctx_t c; if (!get_ctx(&c, self)) return 0;
    void *meta = getp(c.user, "itemMeta");
    vclosure *f = getp(meta, "hasUnlockedItem");
    if (!f) FAIL("itemMeta.hasUnlockedItem not found");
    strcpy(g_out, "OK ");
    int first = 1;
    for (char *id = strtok(args, ","); id; id = strtok(NULL, ",")) {
        vdynamic *r, *a[] = {mkstr(id)};
        if (!callc(f, "hasUnlockedItem", a, 1, &r)) return 0;
        if (rbool(r)) { outf(first ? "%s" : ",%s", id); first = 0; }
    }
    return 1;
}

// AFFIXES itemId a1,a2,... -> affixes the item accepts
static int cmd_affixes(void *self, char *args) {
    ctx_t c; if (!get_ctx(&c, self)) return 0;
    char *id = strtok(args, " "), *list = strtok(NULL, "");
    if (!id) FAIL("usage: AFFIXES id list");
    void *item = new_item(id, 1); if (!item) return 0;
    vclosure *f = getp(item, "canReceiveAffix");
    strcpy(g_out, "OK ");
    int first = 1;
    if (list) for (char *af = strtok(list, ","); af; af = strtok(NULL, ",")) {
        vdynamic *r, *a[] = {mkstr(af)};
        if (!callc(f, "canReceiveAffix", a, 1, &r)) return 0;
        if (rbool(r)) { outf(first ? "%s" : ",%s", af); first = 0; }
    }
    return 1;
}

// SPAWN id level legendary(0/1) mode(r|m) affixes(-|a,b) count
static int drop_item(ctx_t *c, void *item);
static int no_daily(ctx_t *c);
static int cmd_spawn(void *self, char *args) {
    ctx_t c; if (!get_ctx(&c, self)) return 0;
    // Daily Challenge: the game only creates Game.scoring for runs started on a Daily level ("S_*").
    // Spawning is refused there so the trainer can't be used to cheat the Daily leaderboard.
    if (getp(c.game, "scoring")) FAIL("spawning is disabled in Daily runs");
    char id[128], mode[4], afx[8192]; int level, leg, count;
    if (sscanf(args, "%127s %d %d %3s %8191s %d", id, &level, &leg, mode, afx, &count) != 6) FAIL("usage: SPAWN id level legendary mode affixes count");
    if (count < 1) count = 1; if (count > 20) count = 20;
    if (level < 1) level = 1; if (level > 99) level = 99;


    strcpy(g_out, "OK ");
    char skipped[2048] = "";
    for (int n = 0; n < count; n++) {
        void *item = new_item(id, level); if (!item) return 0;
        vdynamic *r;
        if (mode[0] == 'r') {
            // own ItemGen with a random seed -> same affix logic as regular loot
            void *ig = hl_alloc_obj(g_types[T_ITEMGEN]);
            vdynamic *ca[] = {bi((int)(GetTickCount() * 2654435761u + n * 97)), bb(0)};
            if (!construct(T_ITEMGEN, ig, "ItemGen.new", ca, 2)) return 0;
            // ref<T> args cannot go through hl_dyn_call: pass null (= default). Legendary is applied below.
            if (!CALLM(ig, "generateStats", &r, (vdynamic *)item, (vdynamic *)c.user, NULL, NULL, NULL, NULL, NULL, NULL)) return 0;
            if (leg) {
                char buf[8192]; snprintf(buf, sizeof buf, "Legendary,%s", strcmp(afx, "-") ? afx : "");
                char *save;
                for (char *af = strtok_r(buf, ",", &save); af; af = strtok_r(NULL, ",", &save)) {
                    void *s2 = mkstr(af);
                    if (!CALLM(item, "canReceiveAffix", &r, (vdynamic *)s2)) return 0;
                    if (rbool(r) && !CALLM(item, "addAffix", NULL, (vdynamic *)s2, NULL)) return 0;
                }
                if (!CALLM(ig, "finalizeLegendary", NULL, (vdynamic *)item)) return 0;
            }
        } else {
            if (!CALL0(item, "clearAffixes", NULL)) return 0;
            char buf[8192]; snprintf(buf, sizeof buf, "%s%s", leg ? "Legendary," : "", strcmp(afx, "-") ? afx : "");
            char *save;
            for (char *af = strtok_r(buf, ",", &save); af; af = strtok_r(NULL, ",", &save)) {
                void *s = mkstr(af);
                if (!CALLM(item, "canReceiveAffix", &r, (vdynamic *)s)) return 0;
                if (!rbool(r)) { if (n == 0 && strlen(skipped) + strlen(af) + 2 < sizeof skipped) { strcat(skipped, af); strcat(skipped, ","); } continue; }
                if (!CALLM(item, "addAffix", NULL, (vdynamic *)s, NULL)) return 0;
            }
        }
        if (!drop_item(&c, item)) return 0;
    }
    outf("spawned=%d skipped=%s", count, skipped[0] ? skipped : "-");
    return 1;
}

// ---------- cheats (all refused in Daily runs) ----------
static int no_daily(ctx_t *c) {
    if (getp(c->game, "scoring")) FAIL("cheats are disabled in Daily runs");
    return 1;
}

static int g_god;          // god mode wanted
static void *g_god_hero;   // hero instance it was applied to (a new level creates a new hero)

static int set_god(void *hero, int on) {
    if (!CALLM(hero, "toggleFullInvincibility", NULL, bb(on))) return 0;
    g_god_hero = on ? hero : NULL;
    return 1;
}

// RES gold|cells|kills delta
static int cmd_res(void *self, char *args) {
    ctx_t c; if (!get_ctx(&c, self) || !no_daily(&c)) return 0;
    char kind[16]; int d;
    if (sscanf(args, "%15s %d", kind, &d) != 2) FAIL("usage: RES gold|cells|kills delta");
    void *data = getp(c.game, "data");
    if (!data) FAIL("game data not found");
    if (!strcmp(kind, "gold") || !strcmp(kind, "cells")) {
        int gold = kind[0] == 'g';
        const char *m = d >= 0 ? (gold ? "addMoney" : "addCells") : (gold ? "substractMoney" : "substractCells");
        int cur = geti(data, gold ? "money" : "cells");
        int amt = d >= 0 ? d : (-d > cur ? cur : -d);
        if (amt && !CALLM(c.hero, m, NULL, bi(amt), NULL)) return 0;
    } else if (!strcmp(kind, "kills")) {
        int v = geti(data, "killCount") + d; if (v < 0) v = 0;
        hl_dyn_seti(data, H("killCount"), T_i32, v);
        if (geti(data, "maxKillCount") < v) hl_dyn_seti(data, H("maxKillCount"), T_i32, v);
    } else FAIL("unknown resource: %s", kind);
    return 1;
}

// drops `item` on the floor under the hero
static int drop_item(ctx_t *c, void *item) {
    void *drop = hl_alloc_obj(g_types[T_DROP]);
    vdynamic *da[] = {(vdynamic *)c->level, bi(geti(c->hero, "cx")), bi(geti(c->hero, "cy")), (vdynamic *)item, bb(0), NULL};
    if (!construct(T_DROP, drop, "ItemDrop.new", da, 6)) return 0;
    return CALL0(drop, "init", NULL);
}

// STATS nBrutality nTactics nSurvival -> drops real scroll items (the game counts scrolls in the
// inventory to compute tiers, so picking them up applies health, damage and HUD the normal way)
static int cmd_stats(void *self, char *args) {
    ctx_t c; if (!get_ctx(&c, self) || !no_daily(&c)) return 0;
    int n[3];
    if (sscanf(args, "%d %d %d", &n[0], &n[1], &n[2]) != 3) FAIL("usage: STATS b t s");
    static const char *ID[3] = {"BrutalityUp", "TacticUp", "SurvivalUp"};
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < n[i] && k < 20; k++) {
            void *item = new_item(ID[i], 0);
            if (!item || !drop_item(&c, item)) return 0;
        }
    return 1;
}

// refills flasks the way a healing fountain does
static int refill_flasks(void *hero) {
    void *mgr = getp(hero, "mainSkillsManager");
    void *arr = getp(mgr, "skills");
    if (!arr) FAIL("hero skills not found");
    int n = geti(arr, "length");
    uint8_t *va = getp(arr, "array"); // varray: header is 16 bytes on x86
    for (int i = 0; i < n && va; i++) {
        void *sk = ((void **)(va + 16))[i];
        vclosure *f = sk ? getp(sk, "onFountainRefill") : NULL;
        if (f && !callc(f, "onFountainRefill", NULL, 0, NULL)) return 0;
    }
    return 1;
}

// HEAL | FLASKS | CURSE | GOD 0/1
static int cmd_simple(void *self, const char *cmd, char *args) {
    ctx_t c; if (!get_ctx(&c, self) || !no_daily(&c)) return 0;
    if (!strcmp(cmd, "HEAL")) return CALL0(c.hero, "fullHeal", NULL);
    if (!strcmp(cmd, "FLASKS")) return refill_flasks(c.hero);
    if (!strcmp(cmd, "CURSE")) return CALL0(c.hero, "endCurse", NULL);
    if (!strcmp(cmd, "GOD")) { g_god = atoi(args) != 0; return set_god(c.hero, g_god); }
    FAIL("unknown command");
}

// STATE -> current values for the UI
static int cmd_state(void *self) {
    ctx_t c; if (!get_ctx(&c, self)) return 0;
    void *data = getp(c.game, "data");
    snprintf(g_out, g_outcap, "OK gold=%d cells=%d kills=%d brutality=%d tactics=%d survival=%d curse=%d god=%d daily=%d",
             geti(data, "money"), geti(data, "cells"), geti(data, "killCount"), geti(c.hero, "brutalityTier"),
             geti(c.hero, "tacticTier"), geti(c.hero, "survivalTier"), geti(c.hero, "curseCounter"), g_god,
             getp(c.game, "scoring") != NULL);
    return 1;
}

static void run_command(void *self, char *line) {
    g_err[0] = 0; g_out[0] = 0;
    char *sp = strchr(line, ' '); char *args = sp ? sp + 1 : (char *)"";
    if (sp) *sp = 0;
    int ok;
    if (!strcmp(line, "UNLOCKED")) ok = cmd_unlocked(self, args);
    else if (!strcmp(line, "AFFIXES")) ok = cmd_affixes(self, args);
    else if (!strcmp(line, "SPAWN")) ok = cmd_spawn(self, args);
    else if (!strcmp(line, "RES")) ok = cmd_res(self, args);
    else if (!strcmp(line, "STATS")) ok = cmd_stats(self, args);
    else if (!strcmp(line, "STATE")) ok = cmd_state(self);
    else if (!strcmp(line, "HEAL") || !strcmp(line, "FLASKS") || !strcmp(line, "CURSE") || !strcmp(line, "GOD")) {
        ok = cmd_simple(self, line, args);
        if (ok) snprintf(g_out, g_outcap, "OK");
    }
    else if (!strcmp(line, "HERO")) { ctx_t c; ok = get_ctx(&c, self); if (ok) snprintf(g_out, g_outcap, "OK cx=%d cy=%d", geti(c.hero, "cx"), geti(c.hero, "cy")); }
    else { snprintf(g_err, sizeof g_err, "unknown command"); ok = 0; }
    if (ok && !g_out[0]) snprintf(g_out, g_outcap, "OK");
    if (!ok) snprintf(g_out, g_outcap, "ERR %s", g_err[0] ? g_err : "failed");
}

// ---------- single-slot queue between the pipe and the game thread ----------
// state: 0 idle, 1 pending, 2 running, 3 done
static volatile LONG g_state;
static char *g_req;
static HANDLE g_done;

__attribute__((force_align_arg_pointer))
static void __cdecl hero_fixed_update(void *self) {
    if (g_god && self != g_god_hero && g_state != 2) { g_err[0] = 0; set_god(self, 1); }
    if (g_state == 1 && InterlockedCompareExchange(&g_state, 2, 1) == 1) {
        run_command(self, g_req);
        g_state = 3;
        SetEvent(g_done);
    }
    void *t = *(void **)self, *orig = g_horig[0];
    for (int i = 0; i < g_nh; i++) if (g_htype[i] == t) { orig = g_horig[i]; break; }
    ((void(__cdecl *)(void *))orig)(self);
}

static void *type_name_utf8(void *t, char *out, int cap) {
    uint8_t *to = NULL; uint16_t *nm = NULL; uint16_t w[64] = {0};
    out[0] = 0;
    if (safe_read((uint8_t *)t + 4, &to, 4) && safe_read(to + 12, &nm, 4) && safe_read(nm, w, sizeof w - 2))
        WideCharToMultiByte(CP_UTF8, 0, (wchar_t *)w, -1, out, cap, NULL, NULL);
    return out;
}

// hooks the vtable of the live hero's REAL type (a subclass of en.Hero)
static int ensure_hook(char *err, size_t cap) {
    void *cls = class_obj(T_GAME);
    void *game = cls ? hl_dyn_getp(cls, hl_hash_utf8("ME"), T_dyn) : NULL;
    void *hero = game ? hl_dyn_getp(game, hl_hash_utf8("hero"), T_dyn) : NULL;
    if (!hero) { snprintf(err, cap, "ERR no hero (start a run)"); return 0; }
    void *t = NULL, **vobj = NULL, *fn = NULL;
    safe_read(hero, &t, 4);
    for (int i = 0; i < g_nh; i++) if (g_htype[i] == t) return 1;
    char nm[128]; type_name_utf8(t, nm, sizeof nm);
    if (!safe_read((uint8_t *)t + 8, &vobj, 4) || !vobj || !safe_read(vobj + g_pidx, &fn, 4) || !fn) {
        logf_("hero type %s has invalid vobj=%p", nm, (void *)vobj);
        snprintf(err, cap, "ERR invalid hero vtable (%s)", nm); return 0;
    }
    if (fn == (void *)hero_fixed_update) return 1;
    if (g_nh >= MAXH) { snprintf(err, cap, "ERR too many hero types"); return 0; }
    MEMORY_BASIC_INFORMATION sm; DWORD old = 0; int prot = 0;
    VirtualQuery(vobj + g_pidx, &sm, sizeof sm);
    if (!(sm.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY))) {
        if (!VirtualProtect(vobj + g_pidx, 4, PAGE_EXECUTE_READWRITE, &old)) { snprintf(err, cap, "ERR VirtualProtect"); return 0; }
        prot = 1;
    }
    g_htype[g_nh] = t; g_horig[g_nh] = fn; InterlockedIncrement(&g_nh);
    InterlockedExchangePointer(&vobj[g_pidx], (void *)hero_fixed_update);
    if (prot) VirtualProtect(vobj + g_pidx, 4, old, &old);
    logf_("hooked %s (type %p) fixedUpdate=%p protect=0x%lx", nm, t, fn, sm.Protect);
    return 1;
}

// runs on the game thread; times out if the hero is not updating (menu/pause)
static void submit(char *line, char *resp, size_t cap) {
    strncpy(g_req, line, 65535);
    ResetEvent(g_done);
    g_state = 1;
    if (WaitForSingleObject(g_done, 5000) != WAIT_OBJECT_0) {
        if (InterlockedCompareExchange(&g_state, 0, 1) == 1) {
            snprintf(resp, cap, "ERR game paused or not in a run");
            return;
        }
        WaitForSingleObject(g_done, INFINITE); // already running
    }
    snprintf(resp, cap, "%s", g_out);
    g_state = 0;
}

static void handle_line(char *line, char *resp, size_t cap) {
    if (!strncmp(line, "PING", 4)) snprintf(resp, cap, "OK dctrainer %s", VERSION);
    else if (!strncmp(line, "STATUS", 6)) snprintf(resp, cap, "%s %s", g_ready ? "OK" : "ERR", g_status);
    else if (!g_ready) snprintf(resp, cap, "ERR %s", g_status);
    else if (ensure_hook(resp, cap)) submit(line, resp, cap);
}

static CRITICAL_SECTION g_cmd; // one command at a time across clients

static DWORD WINAPI client_thread(LPVOID hp) {
    HANDLE p = hp;
    char *in = malloc(65536), *resp = malloc(65536);
    size_t len = 0; DWORD got;
    while (ReadFile(p, in + len, (DWORD)(65535 - len), &got, NULL) && got) {
        len += got; in[len] = 0;
        char *nl;
        while ((nl = memchr(in, '\n', len))) {
            *nl = 0; if (nl > in && nl[-1] == '\r') nl[-1] = 0;
            EnterCriticalSection(&g_cmd);
            handle_line(in, resp, 65534);
            LeaveCriticalSection(&g_cmd);
            strcat(resp, "\n");
            DWORD w; WriteFile(p, resp, (DWORD)strlen(resp), &w, NULL);
            size_t used = nl - in + 1;
            memmove(in, nl + 1, len - used); len -= used;
        }
        if (len >= 65535) len = 0;
    }
    DisconnectNamedPipe(p); CloseHandle(p); free(in); free(resp);
    return 0;
}

static DWORD WINAPI pipe_thread(LPVOID _) {
    InitializeCriticalSection(&g_cmd);
    for (;;) {
        HANDLE p = CreateNamedPipeW(PIPE_NAME, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT,
                                    PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, NULL);
        if (p == INVALID_HANDLE_VALUE) { Sleep(1000); continue; }
        if (ConnectNamedPipe(p, NULL) || GetLastError() == ERROR_PIPE_CONNECTED)
            CloseHandle(CreateThread(NULL, 0, client_thread, p, 0, NULL));
        else CloseHandle(p);
    }
    return 0;
}

static int install(void) {
    HMODULE hl = GetModuleHandleA("libhl.dll");
    if (!hl) { snprintf(g_status, sizeof g_status, "libhl.dll not loaded"); return 0; }
#define R(n) if (!(*(void **)&n = (void *)GetProcAddress(hl, #n))) { snprintf(g_status, sizeof g_status, "missing export: " #n); return 0; }
    R(hl_hash_utf8) R(hl_dyn_getp) R(hl_dyn_geti) R(hl_dyn_setp) R(hl_dyn_seti)
    R(hl_alloc_obj) R(hl_to_string) R(hl_exception_stack) R(hl_alloc_dynamic) R(hl_alloc_bytes) R(hl_dyn_call_safe)
    if (!(T_dyn = (hl_type *)GetProcAddress(hl, "hlt_dyn")) || !(T_i32 = (hl_type *)GetProcAddress(hl, "hlt_i32")) ||
        !(T_bool = (hl_type *)GetProcAddress(hl, "hlt_bool")) || !(T_bytes = (hl_type *)GetProcAddress(hl, "hlt_bytes"))) {
        snprintf(g_status, sizeof g_status, "missing hlt_* types"); return 0;
    }
    snprintf(g_status, sizeof g_status, "scanning memory for types");
    DWORD t0 = GetTickCount();
    if (!find_types()) { snprintf(g_status, sizeof g_status, "HashLink types not found (unsupported game version?)"); return 0; }
    logf_("scan %lums", GetTickCount() - t0);

    // pindex of fixedUpdate in en.Hero's proto table (safe reads + diagnostics)
    uint8_t *to = TOBJ(g_types[T_HERO]);
    int32_t hdr[11] = {0};
    safe_read(to, hdr, sizeof hdr);
    logf_("tobj %p: %d %d %d name=%08x super=%08x fields=%08x proto=%08x bind=%08x gv=%08x m=%08x rt=%08x",
          (void *)to, hdr[0], hdr[1], hdr[2], hdr[3], hdr[4], hdr[5], hdr[6], hdr[7], hdr[8], hdr[9], hdr[10]);
    int nproto = hdr[1], pidx = -1;
    uint8_t *proto = (uint8_t *)(uintptr_t)hdr[6];
    static const uint16_t FU[] = {'f','i','x','e','d','U','p','d','a','t','e',0};
    for (int stride = 12; stride <= 16 && pidx < 0; stride += 4) {
        for (int i = 0; i < nproto && i < 2000; i++) {
            uint32_t e[4] = {0}; uint16_t nm[12] = {0};
            if (!safe_read(proto + stride * i, e, stride)) break;
            if (i < 3) logf_("proto[%d] s%d: %08x %08x %08x %08x", i, stride, e[0], e[1], e[2], e[3]);
            if (!safe_read((void *)(uintptr_t)e[0], nm, sizeof nm)) continue;
            if (!memcmp(nm, FU, sizeof FU)) { pidx = (int)e[2]; logf_("fixedUpdate i=%d stride=%d findex=%d", i, stride, e[1]); break; }
        }
    }
    if (pidx < 0) { snprintf(g_status, sizeof g_status, "en.Hero.fixedUpdate not found"); return 0; }

    logf_("pindex=%d", pidx);
    g_pidx = pidx;
    if (!class_obj(T_GAME) || !class_obj(T_ITEM) || !class_obj(T_DROP) || !class_obj(T_ITEMGEN)) {
        snprintf(g_status, sizeof g_status, "class objects not found"); return 0;
    }
    logf_("classes ok");
    snprintf(g_status, sizeof g_status, "ready");
    return 1;
}

static DWORD WINAPI init_thread(LPVOID _) {
    char path[MAX_PATH]; GetTempPathA(MAX_PATH, path); strcat(path, "dctrainer.log");
    g_log = fopen(path, "w");
    g_outcap = 65536; g_out = calloc(1, g_outcap); g_req = calloc(1, 65536);
    g_done = CreateEventA(NULL, TRUE, FALSE, NULL);
    CreateThread(NULL, 0, pipe_thread, NULL, 0, NULL);
    g_ready = install();
    logf_("status: %s", g_status);
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD r, LPVOID _) {
    if (r == DLL_PROCESS_ATTACH) { DisableThreadLibraryCalls(h); CreateThread(NULL, 0, init_thread, NULL, 0, NULL); }
    return TRUE;
}
