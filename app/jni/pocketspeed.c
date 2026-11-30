// Pocket Speed native side.
//
// Unity 6 times each frame by display vsync, so speeding up the system clock does nothing to
// the game's animations; they follow Time.timeScale. We multiply every timeScale the game sets
// by the chosen speed and report the game's own value back when it reads it, so the game's
// pauses (timeScale 0) and its own changes keep working and nothing compounds.
//
// Hook point: libunity.so looks up the il2cpp API with dlsym. libunity's dlsym import is pointed
// at a stub that hands Unity a wrapped il2cpp_add_internal_call; as Unity registers its
// internal calls, the Time ones are swapped for ours before any game code resolves them.
//
// Built without the NDK: plain clang against tiny stub libc/libdl/liblog, so only minimal
// declarations are used here (layouts match bionic on arm64).

#include <elf.h>
#include <jni.h>
#include <stddef.h>
#include <stdint.h>

#define EXPORT __attribute__((visibility("default")))
#define HIDDEN __attribute__((visibility("hidden")))

struct dl_phdr_info {
    uintptr_t dlpi_addr;
    const char *dlpi_name;
    const Elf64_Phdr *dlpi_phdr;
    uint16_t dlpi_phnum;
};

extern void *dlsym(void *handle, const char *sym);
extern int mprotect(void *addr, size_t len, int prot);
extern unsigned long getauxval(unsigned long type);
extern int dl_iterate_phdr(int (*cb)(struct dl_phdr_info *, size_t, void *), void *data);
extern int __android_log_print(int prio, const char *tag, const char *fmt, ...);

#define TAG "PocketSpeed"
#define LOGI(...) __android_log_print(4, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(5, TAG, __VA_ARGS__)

#define PROT_READ 1
#define PROT_WRITE 2
#define AT_PAGESZ 6

static int streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int ends_with(const char *s, const char *suffix) {
    size_t n = 0, m = 0;
    while (s[n]) n++;
    while (suffix[m]) m++;
    return n >= m && streq(s + n - m, suffix);
}

// ---- timeScale ----

static volatile float g_speed = 1.0f;  // chosen speed
static float g_game = 1.0f;            // timeScale the game asked for
static float g_applied = 1.0f;         // last value pushed to Unity
static int g_game_known;               // game has set timeScale (else read Unity's default)
static volatile int g_dirty = 1;       // speed changed; apply on Unity's main thread
static uint64_t g_sets, g_applies, g_wrapped;

typedef void (*set_f)(float);
typedef float (*getf_f)(void);
typedef int (*geti_f)(void);
typedef double (*getd_f)(void);

static set_f orig_set_timeScale;
static getf_f orig_get_timeScale, orig_get_deltaTime, orig_get_unscaledDeltaTime, orig_get_time,
    orig_get_unscaledTime, orig_get_smoothDeltaTime, orig_get_realtimeSinceStartup;
static geti_f orig_get_frameCount;
static getd_f orig_get_timeAsDouble, orig_get_realtimeSinceStartupAsDouble;

static void apply(void) {
    if (!orig_set_timeScale || !orig_get_timeScale) return;
    if (!g_game_known) {
        g_game = orig_get_timeScale();
        g_game_known = 1;
    }
    g_applied = g_game * g_speed;
    orig_set_timeScale(g_applied);
    g_applies++;
}

HIDDEN void reveal_init(void);
static int g_reveal_init;
HIDDEN extern int g_theme_active;
HIDDEN void theme_tick(void);

// Called from every wrapped Time getter (Unity's main thread, every frame).
static inline void apply_pending(void) {
    if (__builtin_expect(!g_reveal_init, 0)) {
        g_reveal_init = 1;
        reveal_init();  // il2cpp is up once managed code reads the time
    }
    if (__atomic_load_n(&g_dirty, __ATOMIC_RELAXED) && __atomic_exchange_n(&g_dirty, 0, __ATOMIC_ACQ_REL)) apply();
    if (__builtin_expect(__atomic_load_n(&g_theme_active, __ATOMIC_RELAXED), 0)) theme_tick();  // dark mode
}

static void my_set_timeScale(float v) {
    g_sets++;
    if (!(v >= 0.0f)) {  // NaN / negative: let Unity reject it as usual
        orig_set_timeScale(v);
        return;
    }
    g_game = v;
    g_game_known = 1;
    __atomic_store_n(&g_dirty, 0, __ATOMIC_RELEASE);
    apply();
}

static float my_get_timeScale(void) {
    apply_pending();
    float cur = orig_get_timeScale();
    if (g_game_known && cur == g_applied) return g_game;
    float k = g_speed;
    return k > 0.0f ? cur / k : cur;
}

static float g_last_dt, g_last_udt;  // last deltaTime/unscaledDeltaTime the game read (for dump)

static float my_get_deltaTime(void) { apply_pending(); return g_last_dt = orig_get_deltaTime(); }
static float my_get_unscaledDeltaTime(void) { apply_pending(); return g_last_udt = orig_get_unscaledDeltaTime(); }

#define GETTER(type, name) \
    static type my_##name(void) { apply_pending(); return orig_##name(); }
GETTER(float, get_time)
GETTER(float, get_unscaledTime)
GETTER(float, get_smoothDeltaTime)
GETTER(float, get_realtimeSinceStartup)
GETTER(int, get_frameCount)
GETTER(double, get_timeAsDouble)
GETTER(double, get_realtimeSinceStartupAsDouble)

// Unity's frame number, for once-per-frame work (dark mode). Without the frameCount icall, a
// coarse call counter stands in.
HIDDEN int ps_frame(void) {
    static unsigned calls;
    return orig_get_frameCount ? orig_get_frameCount() : (int)(++calls >> 6);
}

struct icall { const char *name; void **orig; void *wrap; };
#define ICALL(fn) { "UnityEngine.Time::" #fn, (void **)&orig_##fn, (void *)my_##fn }
static const struct icall g_icalls[] = {
    ICALL(set_timeScale),
    ICALL(get_timeScale),
    ICALL(get_deltaTime),
    ICALL(get_unscaledDeltaTime),
    ICALL(get_time),
    ICALL(get_unscaledTime),
    ICALL(get_smoothDeltaTime),
    ICALL(get_realtimeSinceStartup),
    ICALL(get_frameCount),
    ICALL(get_timeAsDouble),
    ICALL(get_realtimeSinceStartupAsDouble),
};
#define NICALLS (sizeof(g_icalls) / sizeof(g_icalls[0]))

typedef void (*add_icall_f)(const char *name, void *fn);
static add_icall_f real_add_internal_call;

// Unity registers bare names ("UnityEngine.Time::get_time"); il2cpp also accepts "name(args)".
static int icall_matches(const char *name, const char *base) {
    while (*base && *name == *base) { name++; base++; }
    return !*base && (!*name || *name == '(');
}

static void my_add_internal_call(const char *name, void *fn) {
    if (name && fn) {
        for (size_t i = 0; i < NICALLS; i++) {
            if (!icall_matches(name, g_icalls[i].name)) continue;
            *g_icalls[i].orig = fn;
            fn = g_icalls[i].wrap;
            g_wrapped++;
            break;
        }
    }
    real_add_internal_call(name, fn);
}

// ---- ELF helpers ----

static uint32_t gnu_hash(const char *s) {
    uint32_t h = 5381;
    for (; *s; s++) h = h * 33 + (uint8_t)*s;
    return h;
}

static uint32_t sysv_hash(const char *s) {
    uint32_t h = 0, g;
    for (; *s; s++) {
        h = (h << 4) + (uint8_t)*s;
        if ((g = h & 0xf0000000u)) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

struct dyninfo {
    uintptr_t bias, relro_lo, relro_hi;
    const Elf64_Sym *symtab;
    const char *strtab;
    const uint32_t *gnuhash, *hash;
    const Elf64_Rela *jmprel, *rela;
    size_t jmprelsz, relasz;
};

static int read_dynamic(struct dl_phdr_info *info, struct dyninfo *d) {
    const Elf64_Dyn *dyn = NULL;
    *d = (struct dyninfo){ .bias = info->dlpi_addr };
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const Elf64_Phdr *ph = &info->dlpi_phdr[i];
        if (ph->p_type == PT_DYNAMIC) dyn = (const Elf64_Dyn *)(d->bias + ph->p_vaddr);
        if (ph->p_type == PT_GNU_RELRO) { d->relro_lo = d->bias + ph->p_vaddr; d->relro_hi = d->relro_lo + ph->p_memsz; }
    }
    if (!dyn) return 0;
    for (; dyn->d_tag != DT_NULL; dyn++) {
        uintptr_t p = dyn->d_un.d_ptr;
        if (p < d->bias) p += d->bias;  // bionic keeps d_ptr unrelocated
        switch (dyn->d_tag) {
            case DT_SYMTAB: d->symtab = (const Elf64_Sym *)p; break;
            case DT_STRTAB: d->strtab = (const char *)p; break;
            case DT_GNU_HASH: d->gnuhash = (const uint32_t *)p; break;
            case DT_HASH: d->hash = (const uint32_t *)p; break;
            case DT_JMPREL: d->jmprel = (const Elf64_Rela *)p; break;
            case DT_PLTRELSZ: d->jmprelsz = dyn->d_un.d_val; break;
            case DT_RELA: d->rela = (const Elf64_Rela *)p; break;
            case DT_RELASZ: d->relasz = dyn->d_un.d_val; break;
        }
    }
    return d->symtab && d->strtab;
}

static const Elf64_Sym *lookup(const struct dyninfo *d, const char *name) {
    if (d->gnuhash) {
        uint32_t nbuckets = d->gnuhash[0], symoffset = d->gnuhash[1], bloom_size = d->gnuhash[2];
        const uint32_t *buckets = (const uint32_t *)((const uint64_t *)(d->gnuhash + 4) + bloom_size);
        const uint32_t *chain = buckets + nbuckets;
        uint32_t h = gnu_hash(name), i = buckets[h % nbuckets];
        if (i < symoffset) return NULL;
        for (;; i++) {
            uint32_t ch = chain[i - symoffset];
            const Elf64_Sym *s = &d->symtab[i];
            if ((ch | 1) == (h | 1) && s->st_shndx != SHN_UNDEF && streq(d->strtab + s->st_name, name)) return s;
            if (ch & 1) return NULL;
        }
    }
    if (d->hash) {
        uint32_t nbucket = d->hash[0];
        const uint32_t *bucket = d->hash + 2, *chain = bucket + nbucket;
        for (uint32_t i = bucket[sysv_hash(name) % nbucket]; i; i = chain[i]) {
            const Elf64_Sym *s = &d->symtab[i];
            if (s->st_shndx != SHN_UNDEF && streq(d->strtab + s->st_name, name)) return s;
        }
    }
    return NULL;
}

struct export_req { const char *lib, *sym; void *addr; uintptr_t base; };

static int find_export_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    struct export_req *r = data;
    struct dyninfo d;
    if (!info->dlpi_name || !ends_with(info->dlpi_name, r->lib) || !read_dynamic(info, &d)) return 0;
    r->base = d.bias;
    const Elf64_Sym *s = r->sym ? lookup(&d, r->sym) : NULL;
    if (s) r->addr = (void *)(d.bias + s->st_value);
    return 1;
}

HIDDEN void *find_export(const char *lib, const char *sym) {
    struct export_req r = { lib, sym, NULL, 0 };
    dl_iterate_phdr(find_export_cb, &r);
    return r.addr;
}

HIDDEN uintptr_t find_base(const char *lib) {
    struct export_req r = { lib, NULL, NULL, 0 };
    dl_iterate_phdr(find_export_cb, &r);
    return r.base;
}

// ---- dlsym stub ----
// bionic's dlsym resolves relative to the caller's linker namespace, so it must keep seeing
// libunity as the caller: the stub only diverts il2cpp_add_internal_call and otherwise
// tail-calls the real dlsym with the original return address.

HIDDEN void *ps_dlsym_interest(void *handle, const char *name) {
    (void)handle;
    if (!name || !streq(name, "il2cpp_add_internal_call")) return NULL;
    if (!real_add_internal_call) real_add_internal_call = (add_icall_f)find_export("libil2cpp.so", name);
    if (!real_add_internal_call) {
        LOGW("il2cpp_add_internal_call not found");
        return NULL;
    }
    LOGI("wrapping il2cpp_add_internal_call");
    return (void *)my_add_internal_call;
}

void ps_fake_dlsym(void *handle, const char *name);
__asm__(
    ".text\n"
    ".globl ps_fake_dlsym\n"
    ".hidden ps_fake_dlsym\n"
    ".type ps_fake_dlsym, %function\n"
    "ps_fake_dlsym:\n"
    "    stp x29, x30, [sp, #-32]!\n"
    "    mov x29, sp\n"
    "    stp x0, x1, [sp, #16]\n"
    "    bl ps_dlsym_interest\n"
    "    cbnz x0, 1f\n"
    "    ldp x0, x1, [sp, #16]\n"
    "    ldp x29, x30, [sp], #32\n"
    "    b dlsym\n"
    "1:  ldp x29, x30, [sp], #32\n"
    "    ret\n"
    ".size ps_fake_dlsym, .-ps_fake_dlsym\n");

// ---- GOT patching (libunity's dlsym import) ----

static int g_patched;

static void patch_slot(uintptr_t slot, void *fn, const struct dyninfo *d) {
    uintptr_t pg = getauxval(AT_PAGESZ);
    if (!pg) pg = 4096;
    void *page = (void *)(slot & ~(pg - 1));
    int in_relro = slot >= d->relro_lo && slot < d->relro_hi;
    if (mprotect(page, pg, PROT_READ | PROT_WRITE) != 0) {
        LOGW("mprotect failed at %p", page);
        return;
    }
    __atomic_store_n((void **)slot, fn, __ATOMIC_RELEASE);
    mprotect(page, pg, in_relro ? PROT_READ : (PROT_READ | PROT_WRITE));
}

static int patch_relocs(const struct dyninfo *d, const Elf64_Rela *rel, size_t count, const char *sym, void *fn) {
    int n = 0;
    for (size_t i = 0; i < count; i++) {
        uint32_t type = ELF64_R_TYPE(rel[i].r_info);
        if (type != R_AARCH64_JUMP_SLOT && type != R_AARCH64_GLOB_DAT) continue;
        if (!streq(d->strtab + d->symtab[ELF64_R_SYM(rel[i].r_info)].st_name, sym)) continue;
        patch_slot(d->bias + rel[i].r_offset, fn, d);
        n++;
    }
    return n;
}

static int patch_unity_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size; (void)data;
    struct dyninfo d;
    if (!info->dlpi_name || !ends_with(info->dlpi_name, "libunity.so") || !read_dynamic(info, &d)) return 0;
    int n = 0;
    if (d.jmprel) n += patch_relocs(&d, d.jmprel, d.jmprelsz / sizeof(Elf64_Rela), "dlsym", (void *)ps_fake_dlsym);
    if (d.rela) n += patch_relocs(&d, d.rela, d.relasz / sizeof(Elf64_Rela), "dlsym", (void *)ps_fake_dlsym);
    LOGI("patched libunity.so @%p (%d dlsym slot%s)", (void *)d.bias, n, n == 1 ? "" : "s");
    __atomic_store_n(&g_patched, n > 0, __ATOMIC_RELEASE);
    return 1;
}

static int ensure_patched(void) {
    // dl_iterate_phdr holds the linker's (recursive) lock, so two threads can't patch at once.
    if (!__atomic_load_n(&g_patched, __ATOMIC_ACQUIRE)) dl_iterate_phdr(patch_unity_cb, NULL);
    return g_patched;
}

// ---- LSPosed native module entry (META-INF/xposed/native_init.list) ----
// LSPosed calls native_init when the module loads this library, then reports every library
// the app loads afterwards; libunity is patched right after it loads, before Unity starts.

typedef void (*NativeOnModuleLoaded)(const char *name, void *handle);
typedef struct { uint32_t version; void *hook_func; void *unhook_func; } NativeAPIEntries;

static void on_library_loaded(const char *name, void *handle) {
    (void)handle;
    if (!g_patched && name && ends_with(name, "libunity.so")) ensure_patched();
}

EXPORT NativeOnModuleLoaded native_init(const NativeAPIEntries *entries) {
    (void)entries;
    return on_library_loaded;
}

// ---- JNI (com.trydent.pocketspeed.Native) ----

EXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)vm; (void)reserved;
    ensure_patched();  // in case libunity is already loaded
    return JNI_VERSION_1_6;
}

EXPORT void JNICALL Java_com_trydent_pocketspeed_Native_setSpeed(JNIEnv *env, jclass cls, jfloat speed) {
    (void)env; (void)cls;
    if (!(speed >= 0.1f && speed <= 100.0f)) speed = 1.0f;
    g_speed = speed;
    __atomic_store_n(&g_dirty, 1, __ATOMIC_RELEASE);  // applied on Unity's next Time call
    LOGI("speed %.2fx", speed);
}

EXPORT jboolean JNICALL Java_com_trydent_pocketspeed_Native_isActive(JNIEnv *env, jclass cls) {
    (void)env; (void)cls;
    return orig_set_timeScale && orig_get_timeScale ? JNI_TRUE : JNI_FALSE;
}

EXPORT void JNICALL Java_com_trydent_pocketspeed_Native_dump(JNIEnv *env, jclass cls) {
    (void)env; (void)cls;
    LOGI("patched=%d wrapped=%llu speed=%.2f game=%.3f applied=%.3f unity=%.3f sets=%llu applies=%llu pending=%d "
         "dt=%.4f udt=%.4f",
         g_patched, (unsigned long long)g_wrapped, g_speed, g_game, g_applied,
         orig_get_timeScale ? orig_get_timeScale() : -1.0f, (unsigned long long)g_sets,
         (unsigned long long)g_applies, g_dirty, g_last_dt, g_last_udt);
}
