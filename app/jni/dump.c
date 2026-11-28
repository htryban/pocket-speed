// Research helper: writes a C#-like listing of every il2cpp class (fields with offsets, methods
// with RVAs) using the il2cpp runtime API. The game's global-metadata.dat is encrypted on disk,
// but the runtime has it decrypted, so this is the easiest way to see the game's types.

#include <jni.h>
#include <stdarg.h>

#include "il2cpp_api.h"

extern int vsnprintf(char *buf, size_t n, const char *fmt, va_list ap);
extern int open(const char *path, int flags, ...);
extern long write(int fd, const void *buf, size_t n);
extern int close(int fd);

#define LOGI PS_LOGI
#define LOGW PS_LOGW

// ---- buffered output ----

static int g_fd = -1;
static char g_buf[1 << 16];
static size_t g_len;

static void flush(void) {
    size_t off = 0;
    while (off < g_len) {
        long n = write(g_fd, g_buf + off, g_len - off);
        if (n <= 0) break;
        off += (size_t)n;
    }
    g_len = 0;
}

__attribute__((format(printf, 1, 2))) static void out(const char *fmt, ...) {
    if (g_len > sizeof(g_buf) - 4096) flush();
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_buf + g_len, sizeof(g_buf) - g_len, fmt, ap);
    va_end(ap);
    if (n > 0) g_len += (size_t)n < sizeof(g_buf) - g_len ? (size_t)n : sizeof(g_buf) - g_len - 1;
}

static void out_type(Typ *t) {
    char *s = t ? il2cpp_type_get_name(t) : NULL;
    out("%s", s ? s : "?");
    if (s) il2cpp_free(s);
}

// ---- dump ----

static const char *access_str(uint32_t f) {  // FIELD_ATTRIBUTE / METHOD_ATTRIBUTE access mask (0x7)
    switch (f & 7) {
        case 1: return "private ";
        case 2: return "private protected ";
        case 3: return "internal ";
        case 4: return "protected ";
        case 5: return "protected internal ";
        case 6: return "public ";
        default: return "";
    }
}

static void dump_class(Cls *k, uintptr_t base) {
    const char *ns = il2cpp_class_get_namespace(k), *name = il2cpp_class_get_name(k);
    int is_enum = il2cpp_class_is_enum(k);
    out("\n// Namespace: %s\n", ns && *ns ? ns : "");
    out("%s%s ", access_str(il2cpp_class_get_flags(k) & 7),
        is_enum ? "enum" : il2cpp_class_is_valuetype(k) ? "struct" : (il2cpp_class_get_flags(k) & 0x20) ? "interface" : "class");
    for (Cls *d = il2cpp_class_get_declaring_type(k), *chain[8]; d;) {  // Outer.Inner
        int n = 0;
        for (; d && n < 8; d = il2cpp_class_get_declaring_type(d)) chain[n++] = d;
        while (n--) out("%s.", il2cpp_class_get_name(chain[n]));
    }
    out("%s", name);
    Cls *parent = il2cpp_class_get_parent(k);
    int sep = 0;
    if (parent && !is_enum && !il2cpp_class_is_valuetype(k)) {
        const char *pn = il2cpp_class_get_name(parent);
        if (!(pn && pn[0] == 'O' && pn[1] == 'b' && pn[2] == 'j' && pn[3] == 'e' && pn[4] == 'c' && pn[5] == 't' && !pn[6])) {
            const char *pns = il2cpp_class_get_namespace(parent);
            out(" : %s%s%s", pns && *pns ? pns : "", pns && *pns ? "." : "", pn);
            sep = 1;
        }
    }
    void *it = NULL;
    for (Cls *i; (i = il2cpp_class_get_interfaces(k, &it));) {
        out("%s%s", sep ? ", " : " : ", il2cpp_class_get_name(i));
        sep = 1;
    }
    out("\n{\n");

    it = NULL;
    for (Fld *f; (f = il2cpp_class_get_fields(k, &it));) {
        int fl = il2cpp_field_get_flags(f);
        out("\t%s%s%s", access_str(fl), (fl & 0x40) ? "const " : (fl & 0x10) ? "static " : "", (fl & 0x20) ? "readonly " : "");
        out_type(il2cpp_field_get_type(f));
        out(" %s", il2cpp_field_get_name(f));
        if (is_enum && (fl & 0x40)) {
            int64_t v = 0;
            il2cpp_field_static_get_value(f, &v);
            out(" = %lld", (long long)v);
        }
        if (!(fl & 0x40)) out("; // 0x%zx", il2cpp_field_get_offset(f));
        out("\n");
    }

    it = NULL;
    for (Mth *m; (m = il2cpp_class_get_methods(k, &it));) {
        uint32_t iflags = 0, fl = il2cpp_method_get_flags(m, &iflags);
        void *ptr = *(void **)m;  // MethodInfo::methodPointer
        if (ptr) out("\t// RVA: 0x%lx\n", (unsigned long)((uintptr_t)ptr - base));
        out("\t%s%s%s", access_str(fl), (fl & 0x10) ? "static " : "", (fl & 0x400) ? "abstract " : (fl & 0x40) ? "virtual " : "");
        out_type(il2cpp_method_get_return_type(m));
        out(" %s(", il2cpp_method_get_name(m));
        uint32_t pc = il2cpp_method_get_param_count(m);
        for (uint32_t i = 0; i < pc; i++) {
            if (i) out(", ");
            out_type(il2cpp_method_get_param(m, i));
            const char *pn = il2cpp_method_get_param_name(m, i);
            out(" %s", pn ? pn : "");
        }
        out(");\n");
    }
    out("}\n");
}

EXPORT void JNICALL Java_com_trydent_pocketspeed_Native_dumpIl2cpp(JNIEnv *env, jclass cls, jstring jpath) {
    (void)cls;
    if (!il2cpp_api_resolve()) return;
    const char *path = (*env)->GetStringUTFChars(env, jpath, NULL);
    g_fd = open(path, 01 | 0100 | 01000, 0644);  // O_WRONLY|O_CREAT|O_TRUNC
    if (g_fd < 0) {
        LOGW("dump: cannot open %s", path);
        (*env)->ReleaseStringUTFChars(env, jpath, path);
        return;
    }
    uintptr_t base = find_base("libil2cpp.so");
    Dom *dom = il2cpp_domain_get();
    Thr *thr = il2cpp_thread_attach(dom);
    size_t nasm = 0, total = 0;
    Asm **asms = il2cpp_domain_get_assemblies(dom, &nasm);
    out("// libil2cpp.so base %p, %zu assemblies\n", (void *)base, nasm);
    for (size_t a = 0; a < nasm; a++) {
        Img *img = il2cpp_assembly_get_image(asms[a]);
        size_t n = il2cpp_image_get_class_count(img);
        out("\n// ===== Image %zu: %s (%zu classes)\n", a, il2cpp_image_get_name(img), n);
        for (size_t i = 0; i < n; i++) {
            Cls *k = il2cpp_image_get_class(img, i);
            if (k) dump_class(k, base);
        }
        total += n;
    }
    flush();
    close(g_fd);
    g_fd = -1;
    if (thr) il2cpp_thread_detach(thr);
    LOGI("dump: %zu classes in %zu assemblies -> %s", total, nasm, path);
    (*env)->ReleaseStringUTFChars(env, jpath, path);
}
