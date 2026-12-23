// Dark mode: darkens the game's white and light-gray backgrounds and panels, and lightens its
// neutral text so it stays readable.
//
// The game's UI (UGUI) gets its light look from two places:
//  1. Color palettes (MtUISystem.MtUI's color palette handler). MtUIColorPaletteSetter components
//     copy a palette entry onto a Graphic: most text (BLACK, GRAY_*), panel tints (WHITE_200) and
//     the page background gradients. Their neutral entries are swapped for dark-theme colors, then
//     every setter re-syncs.
//  2. White or light sprites drawn untinted: panel and button bases, plain white page backgrounds.
//     Once per frame we walk UGUI's GraphicRegistry (every Graphic, grouped by Canvas, read straight
//     from memory) and multiply light, untinted Images/RawImages by a dark tint. Only light colors
//     are touched and the result is dark, so the pass is idempotent; the game re-setting a color
//     just gets it tinted again on the next frame.
// Cards and packs are drawn by "UIRenderStudio" canvases into render textures; those are skipped,
// as is anything with a custom material (holo/gradient effects).
//
// Runs on Unity's main thread, from the Time getter hook (theme_tick). Also holds a research dump
// of the palettes and live Graphics (theme_dump), used to pick the rules above.

#include <jni.h>
#include <stdarg.h>

#include "il2cpp_api.h"

extern int vsnprintf(char *buf, size_t n, const char *fmt, va_list ap);
extern int open(const char *path, int flags, ...);
extern long write(int fd, const void *buf, size_t n);
extern int close(int fd);
extern void *memset(void *s, int c, size_t n);
extern int gettid(void);
extern int prctl(int option, ...);

HIDDEN int ps_frame(void);  // Time.frameCount (pocketspeed.c)

HIDDEN int g_theme_active;  // dark wanted or applied, or a dump pending: tick every frame
static int g_dark_want;  // set from Java
static int g_dump_req;
static char g_dump_path[512];

// ---- small helpers ----

static void *rd(const void *p, int off) { return p && off >= 0 ? *(void *const *)((const char *)p + off) : NULL; }
static int rd32(const void *p, int off) { return p && off >= 0 ? *(const int *)((const char *)p + off) : -1; }

static int str_eq(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

static int contains(const char *s, const char *sub) {
    for (; *s; s++) {
        const char *a = s, *b = sub;
        while (*a && *b && *a == *b) a++, b++;
        if (!*b) return 1;
    }
    return 0;
}

static size_t str_utf8(const void *s, char *o, size_t cap) {  // System.String -> UTF-8
    size_t n = 0;
    if (s && cap) {
        int len = *(const int *)((const char *)s + 0x10);
        const uint16_t *c = (const uint16_t *)((const char *)s + 0x14);
        for (int i = 0; i < len && len < 100000; i++) {
            uint32_t u = c[i];
            if (u == '\n' || u == '\r' || u == '\t') u = ' ';
            if (u >= 0xd800 && u < 0xe000) u = '?';
            size_t need = u < 0x80 ? 1 : u < 0x800 ? 2 : 3;
            if (n + need >= cap) break;
            if (need == 1) o[n++] = (char)u;
            else if (need == 2) { o[n++] = (char)(0xc0 | (u >> 6)); o[n++] = (char)(0x80 | (u & 0x3f)); }
            else { o[n++] = (char)(0xe0 | (u >> 12)); o[n++] = (char)(0x80 | ((u >> 6) & 0x3f)); o[n++] = (char)(0x80 | (u & 0x3f)); }
        }
    }
    if (cap) o[n] = 0;
    return n;
}

static Obj *inv(Mth *m, void *obj, void **p) {
    Obj *exc = NULL;
    Obj *r = m ? il2cpp_runtime_invoke(m, obj, p, &exc) : NULL;
    return exc ? NULL : r;
}

static Mth *meth(Cls *k, const char *name, int argc) {
    for (; k; k = il2cpp_class_get_parent(k)) {
        Mth *m = il2cpp_class_get_method_from_name(k, name, argc);
        if (m) return m;
    }
    return NULL;
}

// Overload whose parameter `idx` (or return value, idx = -1) has this type.
static Mth *meth_sig(Cls *k, const char *name, uint32_t argc, int idx, const char *type) {
    void *it = NULL;
    for (Mth *m; k && (m = il2cpp_class_get_methods(k, &it));) {
        if (!str_eq(il2cpp_method_get_name(m), name) || il2cpp_method_get_param_count(m) != argc) continue;
        char *t = il2cpp_type_get_name(idx < 0 ? il2cpp_method_get_return_type(m) : il2cpp_method_get_param(m, (uint32_t)idx));
        int ok = t && str_eq(t, type);
        if (t) il2cpp_free(t);
        if (ok) return m;
    }
    return NULL;
}

static int is_sub(Cls *c, Cls *k) {
    for (; c && k; c = il2cpp_class_get_parent(c))
        if (c == k) return 1;
    return 0;
}

static uint32_t ptr_hash(const void *p) {
    uint64_t x = (uint64_t)(uintptr_t)p >> 3;
    x ^= x >> 17;
    x *= 0x9e3779b97f4a7c15ull;
    return (uint32_t)(x >> 32);
}

// ---- Unity lookups (resolved once, on the main thread) ----

static struct {
    int state;  // 0 = not yet, 1 = ok, -1 = unavailable
    Cls *graphic, *image, *raw, *text, *tmp, *setter;
    Mth *get_name, *get_go, *get_transform, *get_parent, *find, *sprite_tex, *set_dirty, *set_color, *sync;
    Fld *registry, *handler;
    int cached_ptr, color, material, sprite, raw_tex, tmp_text, tmp_color;
    int s_target, s_key, s_elem_no, s_elem_key;
    int reg_graphics, set_list, handler_dict;
    int p_key, p_desc, p_list, e_no, e_key, e_type, e_c1;
    Cls *gradient;
    Mth *get_comp;
    int grad_c1, override;
    int dict_entries, dict_count, list_items, list_size;  // generic layouts, from the first instance seen
} U;

static int resolve(void) {
    if (U.state) return U.state > 0;
    U.state = -1;
    if (!il2cpp_api_resolve()) return 0;
    Cls *obj = il2cpp_find_class("UnityEngine", "Object");
    Cls *comp = il2cpp_find_class("UnityEngine", "Component");
    Cls *tr = il2cpp_find_class("UnityEngine", "Transform");
    Cls *sprite = il2cpp_find_class("UnityEngine", "Sprite");
    Cls *reg = il2cpp_find_class("UnityEngine.UI", "GraphicRegistry");
    Cls *mtui = il2cpp_find_class("MtUISystem", "MtUI");
    Cls *handler = il2cpp_find_class("MtUISystem", "MtUIColorPaletteHandler");
    Cls *pal = il2cpp_find_class("MtUISystem", "MtUIColorPalette");
    Cls *el = il2cpp_find_class("MtUISystem", "MtUIColorPaletteElement");
    U.graphic = il2cpp_find_class("UnityEngine.UI", "Graphic");
    U.image = il2cpp_find_class("UnityEngine.UI", "Image");
    U.raw = il2cpp_find_class("UnityEngine.UI", "RawImage");
    U.text = il2cpp_find_class("UnityEngine.UI", "Text");
    U.tmp = il2cpp_find_class("TMPro", "TMP_Text");
    U.setter = il2cpp_find_class("MtUISystem", "MtUIColorPaletteSetter");
    if (!obj || !comp || !tr || !sprite || !reg || !mtui || !handler || !pal || !el || !U.graphic ||
        !U.image || !U.raw || !U.setter) return 0;
    U.get_name = meth(obj, "get_name", 0);
    U.find = meth(obj, "FindObjectsByType", 3);
    U.get_go = meth(comp, "get_gameObject", 0);
    U.get_transform = meth(comp, "get_transform", 0);
    U.get_parent = meth(tr, "get_parent", 0);
    U.sprite_tex = meth(sprite, "get_texture", 0);
    U.set_dirty = meth(U.graphic, "SetVerticesDirty", 0);
    U.set_color = meth(U.graphic, "set_color", 1);
    U.sync = meth(U.setter, "SyncColorPaletteElement", 1);
    U.registry = il2cpp_class_get_field_from_name(reg, "s_Instance");
    U.handler = il2cpp_class_get_field_from_name(mtui, "mColorPaletteHandler");
    U.cached_ptr = il2cpp_field_offset(obj, "m_CachedPtr");
    U.color = il2cpp_field_offset(U.graphic, "m_Color");
    U.material = il2cpp_field_offset(U.graphic, "m_Material");
    U.sprite = il2cpp_field_offset(U.image, "m_Sprite");
    U.raw_tex = il2cpp_field_offset(U.raw, "m_Texture");
    U.tmp_text = U.tmp ? il2cpp_field_offset(U.tmp, "m_text") : -1;
    U.tmp_color = U.tmp ? il2cpp_field_offset(U.tmp, "m_fontColor") : -1;
    U.s_target = il2cpp_field_offset(U.setter, "syncTarget");
    U.s_key = il2cpp_field_offset(U.setter, "paletteKey");
    U.s_elem_no = il2cpp_field_offset(U.setter, "paletteElementNo");
    U.s_elem_key = il2cpp_field_offset(U.setter, "paletteElementKey");
    U.reg_graphics = il2cpp_field_offset(reg, "m_Graphics");
    U.gradient = il2cpp_find_class("MtUISystem", "MtUIGradientEffect");
    U.get_comp = meth_sig(comp, "GetComponent", 1, 0, "System.Type");
    U.grad_c1 = U.gradient ? il2cpp_field_offset(U.gradient, "color1") : -1;
    U.override = il2cpp_field_offset(U.image, "m_OverrideSprite");
    U.handler_dict = il2cpp_field_offset(handler, "mColorPaletteKeyDictionary");
    U.p_key = il2cpp_field_offset(pal, "PaletteKey");
    U.p_desc = il2cpp_field_offset(pal, "PaletteDescription");
    U.p_list = il2cpp_field_offset(pal, "ColorPaletteElementList");
    U.e_no = il2cpp_field_offset(el, "ElementNo");
    U.e_key = il2cpp_field_offset(el, "ElementKey");
    U.e_type = il2cpp_field_offset(el, "ColorType");
    U.e_c1 = il2cpp_field_offset(el, "Color1");
    if (!U.get_name || !U.find || !U.get_go || !U.get_transform || !U.get_parent || !U.set_dirty || !U.set_color || !U.sync ||
        !U.registry || !U.handler || U.cached_ptr < 0 || U.color < 0 || U.material < 0 || U.sprite < 0 ||
        U.raw_tex < 0 || U.s_key < 0 || U.s_elem_no < 0 || U.s_elem_key < 0 || U.reg_graphics < 0 ||
        U.handler_dict < 0 || U.p_key < 0 || U.p_list < 0 || U.e_no < 0 || U.e_key < 0 ||
        U.e_type < 0 || U.e_c1 < 0) {
        PS_LOGW("theme: UI classes changed, dark mode unavailable");
        return 0;
    }
    U.state = 1;
    return 1;
}

// Dictionary<ref, ref>: entries of {int hashCode (-1 = free), int next, key, value}.
static int dict_entries(void *dict, char **entries) {
    if (!dict) return 0;
    if (!U.dict_count) {
        Cls *k = il2cpp_object_get_class(dict);
        U.dict_entries = il2cpp_field_offset(k, "_entries");
        U.dict_count = il2cpp_field_offset(k, "_count");
        if (U.dict_entries < 0 || U.dict_count < 0) U.dict_count = -1;
    }
    if (U.dict_count < 0) return 0;
    *entries = rd(dict, U.dict_entries);
    int n = rd32(dict, U.dict_count);
    return *entries && n > 0 && (size_t)n <= *(size_t *)(*entries + 0x18) ? n : 0;
}
#define DICT_KEY(e, i) (*(void **)((e) + 0x20 + (size_t)(i) * 24 + 8))
#define DICT_VAL(e, i) (*(void **)((e) + 0x20 + (size_t)(i) * 24 + 16))
#define DICT_USED(e, i) (*(int *)((e) + 0x20 + (size_t)(i) * 24) >= 0)

// List<ref> -> (items, count)
static int list_items(void *list, void ***items) {
    if (!list) return 0;
    if (!U.list_size) {
        Cls *k = il2cpp_object_get_class(list);
        U.list_items = il2cpp_field_offset(k, "_items");
        U.list_size = il2cpp_field_offset(k, "_size");
        if (U.list_items < 0 || U.list_size < 0) U.list_size = -1;
    }
    if (U.list_size < 0) return 0;
    char *arr = rd(list, U.list_items);
    int n = rd32(list, U.list_size);
    if (!arr || n <= 0 || (size_t)n > *(size_t *)(arr + 0x18)) return 0;
    *items = (void **)(arr + 0x20);
    return n;
}

static const char *name_of(Obj *o, char *buf, size_t cap) {
    buf[0] = 0;
    if (o) str_utf8(inv(U.get_name, o, NULL), buf, cap);
    return buf;
}

static Obj **find_all(Cls *k, int include_inactive, size_t *n) {
    *n = 0;
    Obj *type = il2cpp_type_get_object(il2cpp_class_get_type(k));
    int sort = 0;
    void *p[3] = {type, &include_inactive, &sort};
    char *arr = (char *)inv(U.find, NULL, p);
    if (!arr) return NULL;
    *n = *(size_t *)(arr + 0x18);
    return (Obj **)(arr + 0x20);
}

// ---- colors ----

static float minf(float a, float b) { return a < b ? a : b; }
static float maxf(float a, float b) { return a > b ? a : b; }

// Dark gray text (not a colored or light one).
static int dark_neutral(const float *c) {
    float mn = minf(c[0], minf(c[1], c[2])), mx = maxf(c[0], maxf(c[1], c[2]));
    return c[3] > 0.3f && mx < 0.42f && mx - mn < 0.12f;
}

static const float TEXT_LIGHT[3] = {0.890f, 0.910f, 0.937f};  // ~#e3e8ef

// White or light gray (any slight tint), mostly opaque.
static int light_neutral(const float *c) {
    float mn = minf(c[0], minf(c[1], c[2])), mx = maxf(c[0], maxf(c[1], c[2]));
    return c[3] > 0.5f && mn > 0.75f && mx - mn < 0.16f;
}

static const float BG_TINT[3] = {0.110f, 0.125f, 0.155f};     // page backgrounds -> ~#1c2028
static const float PANEL_TINT[3] = {0.150f, 0.172f, 0.212f};  // panels and buttons -> ~#262c36
static const float RAISED_TINT[3] = {0.235f, 0.262f, 0.318f};  // selected tabs/highlights -> ~#3c4351
static const float SHADOW_TINT[3] = {0.045f, 0.052f, 0.066f};  // drop shadows drawn as light sprites
static const float ACCENT_TINT[3] = {0.420f, 0.430f, 0.470f};  // baked color gradients: dimmed, hue kept
static const float TYPE_TINT[3] = {0.550f, 0.550f, 0.570f};    // energy type gradients on decks
static const float KNOB[3] = {0.667f, 0.714f, 0.780f};         // switch knob -> ~#aab6c7
static const float BUTTON[3] = {0.192f, 0.224f, 0.278f};       // buttons, a step above panels -> ~#313947
static const float GLOW_TINT[3] = {0.200f, 0.210f, 0.235f};    // page backgrounds in a pack's own color
static const float PILL[3] = {0.275f, 0.314f, 0.392f};         // small gray pills under white text -> #465064

static int near_rgb(const float *c, uint32_t rgb) {
    for (int i = 0; i < 3; i++) {
        float d = c[i] - (float)((rgb >> (16 - 8 * i)) & 255) / 255.f;
        if (d > 0.006f || d < -0.006f) return 0;
    }
    return 1;
}

static void set_rgb(float *c, uint32_t rgb) {
    c[0] = (float)((rgb >> 16) & 255) / 255.f;
    c[1] = (float)((rgb >> 8) & 255) / 255.f;
    c[2] = (float)(rgb & 255) / 255.f;
}

// ---- palette ----

// CommonColor entries: text grays become light, panel whites/grays become dark. Saturated accent
// colors and WHITE_100 (text/icons on colored badges and buttons) keep their colors.
static const struct { const char *key; uint32_t rgb; } COMMON_DARK[] = {
    {"BLACK", 0xe8edf4},     {"GRAY_800", 0xd5dce6},  {"GRAY_700", 0xc9d2de},  {"GRAY_600", 0xaab6c7},
    {"GRAY_500", 0x93a1b6},  {"GRAY_400", 0x76849a},  {"GRAY_300", 0x4a5466},  {"GRAY_200", 0x363e4c},
    {"GRAY_100", 0x2a313d},  {"WHITE_200", 0x262c37}, {"SCROLL_BG", 0x20252e}, {"SHADOW", 0x000000},
    {"SHADOW_20", 0x000000}, {"SHADOW_30", 0x000000},
};

// Palettes whose light, near-neutral gradients are page/section backgrounds.
static int bg_gradient_palette(const char *key) {
    return str_eq(key, "CommonGradientColor") || str_eq(key, "AlbumBgGradientColor") ||
           str_eq(key, "ProfireTrophyBgGradientColor");
}

#define MAX_PAL 512
static struct { float *c; float orig[4]; } g_pal[MAX_PAL];
static int g_npal;
static void *g_pal_dict;  // dictionary the dark colors were written into
static int g_pal_size;

static void pal_save(float *c) {
    if (g_npal >= MAX_PAL) return;
    g_pal[g_npal].c = c;
    for (int i = 0; i < 4; i++) g_pal[g_npal].orig[i] = c[i];
    g_npal++;
}

static void *palette_dict(void) {
    Obj *h = NULL;
    il2cpp_field_static_get_value(U.handler, &h);
    return h ? rd(h, U.handler_dict) : NULL;
}

static void palette_darken(void *dict) {
    char *e;
    int n = dict_entries(dict, &e);
    for (int i = 0; i < n; i++) {
        if (!DICT_USED(e, i)) continue;
        void *pal = DICT_VAL(e, i);
        char key[64];
        str_utf8(rd(pal, U.p_key), key, sizeof key);
        int common = str_eq(key, "CommonColor"), grad = bg_gradient_palette(key);
        if (!common && !grad) continue;
        void **els;
        int ne = list_items(rd(pal, U.p_list), &els);
        for (int j = 0; j < ne; j++) {
            char *el = els[j];
            if (!el) continue;
            float *c1 = (float *)(el + U.e_c1);
            if (common) {
                char ek[48];
                str_utf8(rd(el, U.e_key), ek, sizeof ek);
                for (size_t k = 0; k < sizeof COMMON_DARK / sizeof *COMMON_DARK; k++)
                    if (str_eq(ek, COMMON_DARK[k].key)) {
                        pal_save(c1);
                        set_rgb(c1, COMMON_DARK[k].rgb);
                    }
            } else if (rd32(el, U.e_type) == 1 && light_neutral(c1) && light_neutral(c1 + 4)) {
                for (int c = 0; c < 7; c++) {  // gradient: Color1..Color7, 16 bytes apart
                    float *cc = c1 + 4 * c;
                    if (minf(cc[0], minf(cc[1], cc[2])) < 0.75f) continue;
                    pal_save(cc);
                    for (int k = 0; k < 3; k++) cc[k] *= BG_TINT[k];
                }
            }
        }
    }
    g_pal_dict = dict;
    g_pal_size = rd32(dict, U.dict_count);
}

static void palette_restore(void) {
    for (int i = 0; i < g_npal; i++)
        for (int k = 0; k < 4; k++) g_pal[i].c[k] = g_pal[i].orig[k];
    g_npal = 0;
    g_pal_dict = NULL;
}

static void *find_element(void *dict, const char *key, const char *ekey, int eno) {
    char *e;
    int n = dict_entries(dict, &e);
    for (int i = 0; i < n; i++) {
        if (!DICT_USED(e, i)) continue;
        char k[64];
        str_utf8(DICT_KEY(e, i), k, sizeof k);
        if (!str_eq(k, key)) continue;
        void **els;
        int ne = list_items(rd(DICT_VAL(e, i), U.p_list), &els);
        for (int j = 0; j < ne; j++) {
            if (!els[j]) continue;
            if (*ekey) {
                char ek[64];
                str_utf8(rd(els[j], U.e_key), ek, sizeof ek);
                if (str_eq(ek, ekey)) return els[j];
            } else if (rd32(els[j], U.e_no) == eno) {
                return els[j];
            }
        }
        return NULL;
    }
    return NULL;
}

// Re-applies palette colors to every setter, including inactive (pooled) UI.
static void palette_resync(void *dict) {
    size_t n;
    Obj **setters = find_all(U.setter, 1, &n);
    int synced = 0;
    for (size_t i = 0; i < n; i++) {
        char key[64], ekey[64];
        str_utf8(rd(setters[i], U.s_key), key, sizeof key);
        str_utf8(rd(setters[i], U.s_elem_key), ekey, sizeof ekey);
        void *el = find_element(dict, key, ekey, rd32(setters[i], U.s_elem_no));
        if (!el) continue;
        void *p[1] = {el};
        inv(U.sync, setters[i], p);
        synced++;
    }
    PS_LOGI("theme: palette %s (%d colors), %d/%zu setters re-synced", g_npal ? "dark" : "restored", g_npal, synced, n);
}

// ---- per-Graphic pass ----

// Class kind: 0 = leave alone, 1 = Image, 2 = RawImage, 3 = Text, 4 = TextMeshPro.
enum { K_NONE, K_IMAGE, K_RAW, K_TEXT, K_TMP };
#define KIND_SLOTS 512
static struct { Cls *k; int kind; } g_kinds[KIND_SLOTS];

static int class_kind(Cls *k) {
    uint32_t h = ptr_hash(k) & (KIND_SLOTS - 1);
    for (int i = 0; i < KIND_SLOTS; i++, h = (h + 1) & (KIND_SLOTS - 1)) {
        if (g_kinds[h].k == k) return g_kinds[h].kind;
        if (!g_kinds[h].k) {
            g_kinds[h].k = k;
            return g_kinds[h].kind = is_sub(k, U.image) ? K_IMAGE : is_sub(k, U.raw) ? K_RAW
                                     : U.text && is_sub(k, U.text) ? K_TEXT : U.tmp && is_sub(k, U.tmp) ? K_TMP : K_NONE;
        }
    }
    return 0;
}

// Unity objects are cached by (managed pointer, native pointer): a recycled managed address gets
// a different native object, so a stale entry can't match.
#define OBJ_SLOTS 8192
struct obj_ent { void *obj, *native; int val; };

static int obj_cache_get(struct obj_ent *t, Obj *o, int *val) {
    void *nat = rd(o, U.cached_ptr);
    uint32_t h = ptr_hash(o) & (OBJ_SLOTS - 1);
    for (int i = 0; i < OBJ_SLOTS; i++, h = (h + 1) & (OBJ_SLOTS - 1)) {
        if (!t[h].obj) return 0;
        if (t[h].obj == o && t[h].native == nat) {
            *val = t[h].val;
            return 1;
        }
    }
    return 0;
}

static void obj_cache_put(struct obj_ent *t, int *count, Obj *o, int val) {
    if (*count > OBJ_SLOTS * 3 / 4) {
        memset(t, 0, sizeof(struct obj_ent) * OBJ_SLOTS);
        *count = 0;
    }
    uint32_t h = ptr_hash(o) & (OBJ_SLOTS - 1);
    while (t[h].obj && t[h].obj != o) h = (h + 1) & (OBJ_SLOTS - 1);
    if (!t[h].obj) (*count)++;
    t[h].obj = o;
    t[h].native = rd(o, U.cached_ptr);
    t[h].val = val;
}

static struct obj_ent g_sprites[OBJ_SLOTS], g_canvases[OBJ_SLOTS];
static int g_nsprites, g_ncanvases;

// Sprite kinds: panel/background shapes (white or light, meant to be tinted or shown as surfaces),
// selected-tab highlights, illustrations (kept as drawn), or anything else (icons etc.: tinted only
// if the object is named as a base or a selection).
// S_PAGE, S_SHADOW, S_ACCENT: page backgrounds, drop shadows, baked color gradients.
// S_TYPE: deck headers in their energy type's gradient. S_KNOB, S_TRACK: parts of a switch.
// S_FLIP and S_STICKER: icons that a tint can't fix; they get a recolored copy (see dark_sprite).
enum { S_OTHER, S_PANEL, S_RAISED, S_ART, S_PAGE, S_SHADOW, S_ACCENT, S_FLIP, S_STICKER, S_PICT, S_TYPE, S_KNOB, S_TRACK, S_BUTTON, S_ROUND, S_SHINY };

static int sprite_kind(Obj *sp) {
    int v;
    if (obj_cache_get(g_sprites, sp, &v)) return v;
    char nm[96];
    Obj *tex = U.sprite_tex ? inv(U.sprite_tex, sp, NULL) : NULL;
    if (tex && contains(name_of(tex, nm, sizeof nm), "_image")) {
        v = S_ART;  // illustrations ("home_img_battle_bg") live in "*_image" atlases
    } else {
        name_of(sp, nm, sizeof nm);
        v = contains(nm, "item_exp_") ? S_ART  // reward icons, on an object named "base_img"
            : contains(nm, "footer") && contains(nm, "_on") ? S_FLIP
            : contains(nm, "home_icn_") || contains(nm, "library_icn_") ? S_STICKER
            : contains(nm, "cmn_pict_") ? S_PICT
            : contains(nm, "deck_header") ? S_TYPE
            : contains(nm, "diagonal") || contains(nm, "header_bg") ? S_ACCENT
            : contains(nm, "text_shadow") ? S_PAGE  // a soft page-colored patch behind a label
            : contains(nm, "background_img") ? S_PAGE  // pale full-screen picture behind Wonder Pick's pick and result screens
            : contains(nm, "shadow") && !contains(nm, "inner_shadow") ? S_SHADOW
            : contains(nm, "cmn_base_round_r") ? S_ROUND  // S_PANEL, except on buttons
            : contains(nm, "stamina_challenge_br") || contains(nm, "_tab_") ? S_RAISED
            : contains(nm, "base") || contains(nm, "_bg") || contains(nm, "bg_") || contains(nm, "neumorphism") ||
                    contains(nm, "inner_shadow") || contains(nm, "dent_light") || contains(nm, "img_input") || contains(nm, "num_btn")
                ? S_PANEL
                : S_OTHER;
    }
    obj_cache_put(g_sprites, &g_nsprites, sp, v);
    return v;
}

// Canvases that render cards/packs into textures ("UIRenderStudio") are left alone.
static int canvas_skipped(Obj *canvas) {
    int v;
    if (!canvas) return 1;
    if (obj_cache_get(g_canvases, canvas, &v)) return v;
    v = 0;
    Obj *t = inv(U.get_transform, canvas, NULL);
    for (int depth = 0; t && depth < 24 && !v; depth++) {
        char nm[96];
        v = contains(name_of(t, nm, sizeof nm), "RenderStudio");
        t = inv(U.get_parent, t, NULL);
    }
    obj_cache_put(g_canvases, &g_ncanvases, canvas, v);
    return v;
}

// What we changed, so turning dark mode off can put it back.
#define REC_SLOTS 16384
static struct rec { Obj *g; float orig[4], dark[4]; } g_recs[REC_SLOTS];
static int g_nrecs;

static void rec_put(Obj *g, const float *orig, const float *dark) {
    if (g_nrecs > REC_SLOTS * 3 / 4) return;  // full: the rest only resets when the game restarts
    uint32_t h = ptr_hash(g) & (REC_SLOTS - 1);
    while (g_recs[h].g && g_recs[h].g != g) h = (h + 1) & (REC_SLOTS - 1);
    if (!g_recs[h].g) g_nrecs++;
    g_recs[h].g = g;
    for (int i = 0; i < 4; i++) g_recs[h].orig[i] = orig[i], g_recs[h].dark[i] = dark[i];
}

static struct rec *rec_get(Obj *g) {
    uint32_t h = ptr_hash(g) & (REC_SLOTS - 1);
    for (int i = 0; i < REC_SLOTS && g_recs[h].g; i++, h = (h + 1) & (REC_SLOTS - 1))
        if (g_recs[h].g == g) return &g_recs[h];
    return NULL;
}

// TextMeshPro keeps its own font color (set through its color property); everything else uses
// Graphic.m_Color, which we write directly before marking the mesh dirty.
static float *color_of(Obj *g, int kind) {
    return (float *)((char *)g + (kind == K_TMP ? U.tmp_color : U.color));
}

static void set_color(Obj *g, int kind, const float *rgba) {
    if (kind == K_TMP) {
        float c[4] = {rgba[0], rgba[1], rgba[2], rgba[3]};
        void *p[1] = {c};
        inv(il2cpp_object_get_virtual_method(g, U.set_color), g, p);
        return;
    }
    float *c = color_of(g, kind);
    for (int i = 0; i < 4; i++) c[i] = rgba[i];
    inv(il2cpp_object_get_virtual_method(g, U.set_dirty), g, NULL);
}

static int restore_graphic(Obj *g);

static struct obj_ent g_gonames[OBJ_SLOTS];
static int g_ngonames;

// A light image whose GameObject is named as a selection highlight ("select_img") or a
// base/background ("gauge_base_img", "bg_img"): S_RAISED, S_PANEL or S_OTHER.
static int object_kind(Obj *g) {
    int v;
    if (obj_cache_get(g_gonames, g, &v)) return v;
    char nm[96];
    name_of(g, nm, sizeof nm);  // a Component's name is its GameObject's
    v = !contains(nm, "dent") && (contains(nm, "white_img") || contains(nm, "white_bg") || contains(nm, "white_cover")) ? S_PAGE
        : contains(nm, "shiny_img") || contains(nm, "color_bg_img") ? S_SHINY  // colored bands on the hub pages
        : contains(nm, "gradient_img") ? S_ACCENT
        : contains(nm, "select") ? S_RAISED : contains(nm, "base") || contains(nm, "bg") ? S_PANEL : S_OTHER;
    if (contains(nm, "btn_base") || contains(nm, "btn_inner")) {  // the knob is named after its parent
        if (contains(nm, "btn_base")) v = S_BUTTON;
        Obj *t = inv(U.get_transform, g, NULL);
        for (int up = 0; t && up < 2; up++) {
            t = inv(U.get_parent, t, NULL);
            if (t && str_eq(name_of(t, nm, sizeof nm), "toggle_elm")) v = S_KNOB;
        }
    } else if (str_eq(nm, "off_img")) {
        v = S_TRACK;
    }
    obj_cache_put(g_gonames, &g_ngonames, g, v);
    return v;
}

static struct obj_ent g_materials[OBJ_SLOTS];
static int g_nmaterials;

// Effect materials that still draw the sprite times its color: the holo shine gradients laid
// over panels (1), and the effect that grays out a button or lets it pulse (2, only for the button's
// base). Others (badge fills, blurs, card render materials) are left alone.
static int material_tintable(Obj *mat) {
    int v;
    if (obj_cache_get(g_materials, mat, &v)) return v;
    char nm[96];
    name_of(mat, nm, sizeof nm);
    v = contains(nm, "HoloGraphic") ? 1 : contains(nm, "LtUI-ColorEffect") ? 2 : 0;
    obj_cache_put(g_materials, &g_nmaterials, mat, v);
    return v;
}

// ---- gradients ----

static struct obj_ent g_grads[OBJ_SLOTS];
static int g_ngrads;
static void *g_grad_ptrs[OBJ_SLOTS];
static int g_ngrad_ptrs = 1;  // 0 = no gradient

// Color1 of the image's gradient effect (Color2.. follow, 16 bytes apart), or NULL.
static const float *gradient_of(Obj *g) {
    if (!U.get_comp || U.grad_c1 < 0) return NULL;
    int v;
    if (!obj_cache_get(g_grads, g, &v)) {
        static Obj *type;
        if (!type) il2cpp_gchandle_new(type = il2cpp_type_get_object(il2cpp_class_get_type(U.gradient)), 0);
        void *p[1] = {type};
        Obj *ef = inv(U.get_comp, g, p);
        v = 0;
        if (ef) {
            if (g_ngrad_ptrs >= OBJ_SLOTS) {  // full: start over
                memset(g_grads, 0, sizeof g_grads);
                g_ngrads = 0;
                g_ngrad_ptrs = 1;
            }
            g_grad_ptrs[v = g_ngrad_ptrs++] = ef;
        }
        obj_cache_put(g_grads, &g_ngrads, g, v);
    }
    return v ? (const float *)((char *)g_grad_ptrs[v] + U.grad_c1) : NULL;
}

// Gradient effects multiply the image's color. A gradient that is already dark (from the palette)
// must not be tinted again: returns 0. A strong color of its own (the cyan "available" buttons)
// is meant to stand out: returns 2, and only full-page backgrounds are dimmed.
// Pale ones get a tint in their own hue, strengthened, since a neutral tint would leave them gray.
static int gradient_tint(const float *gr, float *tint) {
    float m[3], mx = 0, mn = 1, chroma = 0;
    for (int k = 0; k < 3; k++) m[k] = (gr[k] + gr[4 + k]) / 2;
    for (int e = 0; e < 2; e++) {
        const float *c = gr + 4 * e;
        chroma = maxf(chroma, maxf(c[0], maxf(c[1], c[2])) - minf(c[0], minf(c[1], c[2])));
    }
    mx = maxf(m[0], maxf(m[1], m[2]));
    mn = minf(m[0], minf(m[1], m[2]));
    if (mx < 0.3f) return 0;
    if (mx - mn < 0.07f && chroma <= 0.42f) return 1;  // neutral: use the caller's tint
    for (int k = 0; k < 3; k++) {
        float q = m[k] / mx, q2 = q * q;
        tint[k] = 0.36f * q2 * q2 + 0.03f;
    }
    return chroma > 0.42f ? 2 : 1;
}

// ---- recolored sprites ----

// Icons with baked colors (dark glyphs, white sticker outlines) get a recolored copy, shown through
// Image.overrideSprite so the game's own sprite reference stays intact.
#define MAX_DARK_SPRITES 256
static struct obj_ent g_swaps[OBJ_SLOTS], g_ours[OBJ_SLOTS];
static int g_nswaps, g_nours;
static Obj *g_dark_sprites[MAX_DARK_SPRITES];
static int g_ndark_sprites = 1, g_sprite_budget;

static struct {
    int state;
    Cls *tex2d;
    Mth *tex_w, *tex_h, *wrap, *hide, *ctor, *read, *raw, *load, *apply;
    Mth *rect, *trect, *toff, *pivot, *ppu, *border, *rot, *create, *set_override;
    Mth *rt_get, *rt_release, *rt_active, *rt_set_active, *blit;
} T;

static int sprite_api(void) {
    if (T.state) return T.state > 0;
    T.state = -1;
    Cls *obj = il2cpp_find_class("UnityEngine", "Object"), *tex = il2cpp_find_class("UnityEngine", "Texture");
    Cls *spr = il2cpp_find_class("UnityEngine", "Sprite"), *rt = il2cpp_find_class("UnityEngine", "RenderTexture");
    Cls *gfx = il2cpp_find_class("UnityEngine", "Graphics");
    T.tex2d = il2cpp_find_class("UnityEngine", "Texture2D");
    if (!obj || !tex || !spr || !rt || !gfx || !T.tex2d || U.override < 0) return 0;
    Mth *const m[] = {
        T.tex_w = meth(tex, "get_width", 0), T.tex_h = meth(tex, "get_height", 0), T.hide = meth(obj, "set_hideFlags", 1),
        T.ctor = meth_sig(T.tex2d, ".ctor", 4, 2, "UnityEngine.TextureFormat"), T.read = meth(T.tex2d, "ReadPixels", 3),
        T.raw = meth_sig(T.tex2d, "GetRawTextureData", 0, -1, "System.Byte[]"),
        T.load = meth_sig(T.tex2d, "LoadRawTextureData", 1, 0, "System.Byte[]"), T.apply = meth(T.tex2d, "Apply", 2),
        T.rect = meth(spr, "get_rect", 0), T.trect = meth(spr, "get_textureRect", 0),
        T.toff = meth(spr, "get_textureRectOffset", 0), T.pivot = meth(spr, "get_pivot", 0),
        T.ppu = meth(spr, "get_pixelsPerUnit", 0), T.border = meth(spr, "get_border", 0),
        T.rot = meth(spr, "get_packingRotation", 0), T.create = meth(spr, "Create", 7),
        T.set_override = meth(U.image, "set_overrideSprite", 1), T.rt_get = meth(rt, "GetTemporary", 5),
        T.rt_release = meth(rt, "ReleaseTemporary", 1), T.rt_active = meth(rt, "get_active", 0),
        T.rt_set_active = meth(rt, "set_active", 1), T.blit = meth(gfx, "Blit", 4),
    };
    for (size_t i = 0; i < sizeof m / sizeof *m; i++)
        if (!m[i]) {
            PS_LOGW("theme: sprite method %zu missing, icons keep their colors", i);
            return 0;
        }
    T.wrap = meth(tex, "set_wrapMode", 1);
    T.state = 1;
    return 1;
}

static int unbox(Mth *m, Obj *o, void *out, size_t n) {
    const char *r = inv(m, o, NULL);
    if (r) for (size_t i = 0; i < n; i++) ((char *)out)[i] = r[0x10 + i];
    return r != NULL;
}

static float ramp(float x, float a, float b) {
    x = (x - a) / (b - a);
    return x < 0 ? 0 : x > 1 ? 1 : x;
}

static void recolor(uint8_t *px, int n, int mode) {
    static const float STICKER_BASE[3] = {0.215f, 0.245f, 0.305f}, GRAY_INK[3] = {0.735f, 0.780f, 0.850f};
    for (int i = 0; i < n; i++, px += 4) {
        if (!px[3]) continue;
        float c[3] = {(float)px[0] / 255.f, (float)px[1] / 255.f, (float)px[2] / 255.f};
        float mn = minf(c[0], minf(c[1], c[2])), mx = maxf(c[0], maxf(c[1], c[2]));
        for (int k = 0; k < 3; k++) {
            float v;
            if (mode == S_FLIP) {  // dark glyph -> light, white cut-outs -> panel
                float w = ramp(mx, 0.45f, 0.95f);
                v = TEXT_LIGHT[k] * (1 - w) + PANEL_TINT[k] * w;
            } else {  // take the white out of the pixel and put the dark base in its place
                float w = ramp(mn, 0.55f, 0.92f), color = ramp(mx - mn, 0.12f, 0.24f);
                float gray = GRAY_INK[k] + (STICKER_BASE[k] - GRAY_INK[k]) * ramp(mn, 0.66f, 0.92f);
                v = (c[k] * (1 - w) + STICKER_BASE[k] * w) * color + gray * (1 - color);
            }
            px[k] = (uint8_t)(maxf(0, minf(1, v)) * 255.f + 0.5f);
        }
    }
}

static Obj *make_dark_sprite(Obj *sp, int mode) {
    float r[4], tr[4], off[2], pivot[2], border[4], ppu;
    int rot = 0, tw = 0, th = 0;
    Obj *tex = inv(U.sprite_tex, sp, NULL);
    if (!tex || !unbox(T.rect, sp, r, 16) || !unbox(T.trect, sp, tr, 16) || !unbox(T.toff, sp, off, 8) ||
        !unbox(T.pivot, sp, pivot, 8) || !unbox(T.ppu, sp, &ppu, 4) || !unbox(T.border, sp, border, 16) ||
        !unbox(T.rot, sp, &rot, 4) || !unbox(T.tex_w, tex, &tw, 4) || !unbox(T.tex_h, tex, &th, 4)) return NULL;
    int w = (int)(r[2] + 0.5f), h = (int)(r[3] + 0.5f);          // full sprite
    int iw = (int)(tr[2] + 0.5f), ih = (int)(tr[3] + 0.5f);      // trimmed part stored in the atlas
    int ox = (int)(off[0] + 0.5f), oy = (int)(off[1] + 0.5f);
    if (rot || iw < 1 || ih < 1 || w > 1024 || h > 1024 || tw < 1 || th < 1 || ox < 0 || oy < 0 || ox + iw > w || oy + ih > h) return NULL;

    Obj *t2 = il2cpp_object_new(T.tex2d);
    int fmt = 4 /* RGBA32 */, no = 0, yes = 1, zero = 0, clamp = 1, keep = 61 /* HideAndDontSave */;
    void *pc[4] = {&w, &h, &fmt, &no};
    if (!t2) return NULL;
    void *handle = il2cpp_gchandle_new(t2, 0);  // kept for the life of the process
    (void)handle;
    inv(T.ctor, t2, pc);
    if (!rd(t2, U.cached_ptr)) return NULL;
    void *ph[1] = {&keep}, *pw[1] = {&clamp};
    inv(T.hide, t2, ph);
    if (T.wrap) inv(T.wrap, t2, pw);

    // The atlas isn't CPU-readable: draw the sprite's part into a render texture and read that back.
    void *pg[5] = {&iw, &ih, &zero, &zero, &zero};
    Obj *rt = inv(T.rt_get, NULL, pg), *prev = inv(T.rt_active, NULL, NULL);
    if (!rt) return NULL;
    float scale[2] = {(float)iw / (float)tw, (float)ih / (float)th}, offset[2] = {tr[0] / (float)tw, tr[1] / (float)th};
    void *pb[4] = {tex, rt, scale, offset}, *pa[1] = {rt}, *pp[1] = {prev};
    inv(T.blit, NULL, pb);
    char *raw = inv(T.raw, t2, NULL);
    size_t len = (size_t)w * (size_t)h * 4;
    if (raw && *(size_t *)(raw + 0x18) >= len) {  // start from transparent
        memset(raw + 0x20, 0, len);
        void *pl[1] = {raw};
        inv(T.load, t2, pl);
    }
    inv(T.rt_set_active, NULL, pa);
    float src[4] = {0, 0, (float)iw, (float)ih};
    void *pr[3] = {src, &ox, &oy};
    inv(T.read, t2, pr);
    inv(T.rt_set_active, NULL, pp);
    inv(T.rt_release, NULL, pa);
    raw = inv(T.raw, t2, NULL);
    if (!raw || *(size_t *)(raw + 0x18) < len) return NULL;
    recolor((uint8_t *)raw + 0x20, w * h, mode);
    void *pl[1] = {raw}, *py[2] = {&no, &yes};
    inv(T.load, t2, pl);
    inv(T.apply, t2, py);

    float full[4] = {0, 0, (float)w, (float)h}, pv[2] = {pivot[0] / (float)w, pivot[1] / (float)h};
    void *ps[7] = {t2, full, pv, &ppu, &zero, &zero, border};
    Obj *ns = inv(T.create, NULL, ps);
    if (!ns) return NULL;
    il2cpp_gchandle_new(ns, 0);
    inv(T.hide, ns, ph);
    return ns;
}

static Obj *dark_sprite(Obj *sp, int mode) {
    int v;
    if (obj_cache_get(g_swaps, sp, &v)) return g_dark_sprites[v];
    if (!sprite_api() || g_ndark_sprites >= MAX_DARK_SPRITES || g_sprite_budget <= 0) return NULL;
    g_sprite_budget--;
    Obj *ns = make_dark_sprite(sp, mode);
    v = 0;
    if (ns) {
        g_dark_sprites[v = g_ndark_sprites++] = ns;
        obj_cache_put(g_ours, &g_nours, ns, 1);
    }
    obj_cache_put(g_swaps, &g_nswaps, sp, v);
    return ns;
}

// Shows the recolored copy of the image's sprite, or takes ours off again if it no longer applies.
static int swap_sprite(Obj *g, int sk, Obj *sp) {
    if (U.override < 0) return 0;
    Obj *cur = rd(g, U.override), *want = sp && (sk == S_FLIP || sk == S_STICKER) ? dark_sprite(sp, sk) : NULL;
    int v;
    if (cur == want || (cur && !obj_cache_get(g_ours, cur, &v)) || !sprite_api()) return 0;
    void *p[1] = {want};
    inv(T.set_override, g, p);
    return 1;
}

static int darken_graphic(Obj *g) {
    int kind = class_kind(il2cpp_object_get_class(g));
    if (!kind || (kind == K_TMP && U.tmp_color < 0)) return 0;
    float *c = color_of(g, kind);
    if (kind == K_TEXT || kind == K_TMP) {  // dark gray text -> light
        if (!dark_neutral(c)) return 0;
        float l[4] = {TEXT_LIGHT[0], TEXT_LIGHT[1], TEXT_LIGHT[2], c[3]};
        rec_put(g, c, l);
        set_color(g, kind, l);
        return 1;
    }
    Obj *mat = rd(g, U.material);
    Obj *sp = kind == K_IMAGE ? rd(g, U.sprite) : NULL;
    int sk = sp ? sprite_kind(sp) : S_OTHER;
    int round = sk == S_ROUND;
    if (round) sk = S_PANEL;
    int swapped = kind == K_IMAGE ? swap_sprite(g, mat ? S_OTHER : sk, sp) : 0;
    int mk = mat ? material_tintable(mat) : 1;
    if (!mk || (mk == 2 && (kind != K_IMAGE || object_kind(g) != S_BUTTON))) return restore_graphic(g);  // e.g. a badge got its fill after we tinted it
    const float *set = NULL, *tint = NULL;
    if (kind == K_IMAGE && !light_neutral(c)) {
        if (mat && object_kind(g) == S_ACCENT) {  // the game may assign the gradient after we tinted the panel
            struct rec *r = rec_get(g);
            const float *gr = r ? gradient_of(g) : NULL;
            float h[3] = {-1, 0, 0}, diff = 0;
            if (gr && c[0] == r->dark[0] && c[1] == r->dark[1] && c[2] == r->dark[2] && gradient_tint(gr, h) && h[0] >= 0) {
                float o[4], d[4] = {0, 0, 0, c[3]};
                for (int k = 0; k < 4; k++) o[k] = r->orig[k];
                for (int k = 0; k < 3; k++) d[k] = o[k] * h[k], diff = maxf(diff, maxf(d[k] - c[k], c[k] - d[k]));
                if (diff > 0.004f) {
                    rec_put(g, o, d);
                    set_color(g, kind, d);
                }
            }
            return swapped;
        }
        // Palette colors land here already darkened; a few need another role than their palette entry.
        if (sk == S_PICT && dark_neutral(c)) set = TEXT_LIGHT;
        else if ((near_rgb(c, 0x262c37) || near_rgb(c, 0x20252e)) && object_kind(g) == S_PAGE) set = BG_TINT;
        else if (near_rgb(c, 0x262c37) && object_kind(g) == S_KNOB) set = KNOB;
        else if (round && near_rgb(c, 0x262c37) && object_kind(g) == S_BUTTON) set = BUTTON;
        else if (near_rgb(c, 0x2a313d) && object_kind(g) == S_TRACK) set = PILL;
        else if (sk == S_PANEL && near_rgb(c, 0x899ab2)) set = PANEL_TINT;  // cover on boards already picked
        else if (sk == S_PANEL && (near_rgb(c, 0x93a1b6) || near_rgb(c, 0x76849a) || near_rgb(c, 0xaab6c7))) set = PILL;
        else return swapped;
        float d[4] = {set[0], set[1], set[2], c[3]};
        rec_put(g, c, d);
        set_color(g, kind, d);
        return 1;
    }
    if (!light_neutral(c)) return swapped;
    const float *gr = gradient_of(g);
    float hue[3] = {-1, 0, 0};
    if (sk == S_TYPE) tint = TYPE_TINT;
    else if (gr) {
        int t = gradient_tint(gr, hue);
        if (!t) return swapped;
        if (t == 2 && mat && object_kind(g) == S_ACCENT) {
            // a panel's own shiny backdrop (the packs on the home page): dimmed in its hue
        } else if (t == 2) {
            hue[0] = -1;
            if (kind != K_IMAGE || sp || object_kind(g) == S_SHINY) return swapped;
            tint = GLOW_TINT;
        }
    }
    if (tint) {
        // decided above
    } else if (kind == K_IMAGE) {
        if (sk == S_OTHER) sk = object_kind(g);
        if (sk == S_PANEL && sp && object_kind(g) == S_PAGE) sk = S_PAGE;
        if (sk == S_BUTTON || sk == S_KNOB) sk = S_PANEL;  // named btn_base: a button's shape
        else if (sk == S_TRACK || sk == S_SHINY) sk = S_OTHER;
        if (!sp || sk == S_PAGE) tint = BG_TINT;  // plain white rectangle: a page background
        else if (sk == S_PANEL) tint = PANEL_TINT;
        else if (sk == S_RAISED) tint = RAISED_TINT;
        else if (sk == S_SHADOW) tint = SHADOW_TINT;
        else if (sk == S_ACCENT) tint = ACCENT_TINT;
        else return swapped;
        if (mat && mk == 1 && sp && sk == S_PANEL) tint = ACCENT_TINT;  // holo gradient laid over a panel
    } else {
        if (rd(g, U.raw_tex)) return restore_graphic(g);  // e.g. a blurred screen snapshot arrived after we tinted it
        tint = BG_TINT;
    }
    if (hue[0] >= 0 && tint != SHADOW_TINT) tint = hue;
    float d[4] = {c[0] * tint[0], c[1] * tint[1], c[2] * tint[2], c[3]};
    rec_put(g, c, d);
    set_color(g, kind, d);
    return 1;
}

static int restore_graphic(Obj *g) {
    int kind = class_kind(il2cpp_object_get_class(g));
    if (kind == K_IMAGE) swap_sprite(g, S_OTHER, NULL);
    struct rec *r = g_nrecs ? rec_get(g) : NULL;
    if (!r) return 0;
    float *c = color_of(g, kind);
    int same = c[0] == r->dark[0] && c[1] == r->dark[1] && c[2] == r->dark[2];
    if (same) {
        float o[4] = {r->orig[0], r->orig[1], r->orig[2], c[3]};  // keep any fade the game applied since
        set_color(g, kind, o);
    }
    return same;
}

// Calls fn on every Graphic registered with a canvas that isn't skipped (disabled ones included).
static int for_each_graphic(int (*fn)(Obj *)) {
    Obj *reg = NULL;
    il2cpp_field_static_get_value(U.registry, &reg);
    char *e;
    int n = dict_entries(rd(reg, U.reg_graphics), &e), changed = 0;
    for (int i = 0; i < n; i++) {
        if (!DICT_USED(e, i) || canvas_skipped(DICT_KEY(e, i))) continue;
        void *set = DICT_VAL(e, i);
        if (!U.set_list && set) {  // IndexedSet<Graphic>: generic, so read the offset off an instance
            U.set_list = il2cpp_field_offset(il2cpp_object_get_class(set), "m_List");
            if (U.set_list <= 0) U.set_list = -1;
        }
        if (U.set_list < 0) return changed;
        void **gs;
        int ng = list_items(rd(set, U.set_list), &gs);
        for (int j = 0; j < ng; j++)
            if (gs[j]) changed += fn(gs[j]);
    }
    return changed;
}

// ---- research dump ----

static int g_dark_on;  // whether dark mode is currently applied
static int g_tinted;   // graphics recolored since it went on (shown by the dump)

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

static void color_out(const float *c) {
    int v[4];
    for (int i = 0; i < 4; i++) v[i] = (int)(c[i] * 255 + .5f) & 255;
    out("#%02x%02x%02x/%02x", v[0], v[1], v[2], v[3]);
}

static void path_of(Obj *comp, char *buf, size_t cap) {  // "ancestor/.../self", last 6 levels
    Obj *chain[6];
    int n = 0;
    for (Obj *t = inv(U.get_transform, comp, NULL); t && n < 6; t = inv(U.get_parent, t, NULL)) chain[n++] = t;
    size_t len = 0;
    for (int i = n - 1; i >= 0; i--) {
        char nm[64];
        name_of(chain[i], nm, sizeof nm);
        for (const char *s = nm; *s && len + 2 < cap; s++) buf[len++] = *s;
        if (i && len + 2 < cap) buf[len++] = '/';
    }
    buf[len] = 0;
}

static void dump_palettes(void) {
    char *e;
    int n = dict_entries(palette_dict(), &e);
    out("# palettes: %d\n", n);
    for (int i = 0; i < n; i++) {
        if (!DICT_USED(e, i)) continue;
        void *pal = DICT_VAL(e, i);
        char key[128], desc[256];
        str_utf8(rd(pal, U.p_key), key, sizeof key);
        str_utf8(rd(pal, U.p_desc), desc, sizeof desc);
        void **els;
        int ne = list_items(rd(pal, U.p_list), &els);
        out("P %s | %s | %d\n", key, desc, ne);
        for (int j = 0; j < ne; j++) {
            if (!els[j]) continue;
            char ek[128];
            str_utf8(rd(els[j], U.e_key), ek, sizeof ek);
            int type = rd32(els[j], U.e_type);
            out("  E %d %s %s ", rd32(els[j], U.e_no), ek, type ? "grad" : "norm");
            for (int c = 0; c < (type ? 7 : 1); c++) {
                color_out((const float *)((char *)els[j] + U.e_c1 + 16 * c));
                out(" ");
            }
            out("\n");
        }
    }
}

static void dump_graphics(void) {
    size_t ns, ng;
    Obj **setters = find_all(U.setter, 1, &ns);
    static Obj *set_go[4096];
    size_t nsg = 0;
    out("\n# palette setters: %zu\n", ns);
    for (size_t i = 0; i < ns; i++) {
        char key[96], ekey[96], path[256];
        str_utf8(rd(setters[i], U.s_key), key, sizeof key);
        str_utf8(rd(setters[i], U.s_elem_key), ekey, sizeof ekey);
        path_of(setters[i], path, sizeof path);
        out("S %zu target=%d %s/%s#%d %s\n", i, rd32(setters[i], U.s_target), key, ekey, rd32(setters[i], U.s_elem_no), path);
        if (nsg < 4096) set_go[nsg++] = inv(U.get_go, setters[i], NULL);
    }
    Obj **gs = find_all(U.graphic, 1, &ng);
    Cls *goc = il2cpp_find_class("UnityEngine", "GameObject");
    Mth *active = goc ? meth(goc, "get_activeInHierarchy", 0) : NULL;
    out("\n# graphics: %zu\n", ng);
    for (size_t i = 0; i < ng; i++) {
        Obj *g = gs[i];
        char path[256], extra[160];
        Cls *k = il2cpp_object_get_class(g);
        const char *ns2 = il2cpp_class_get_namespace(k);
        out("G %s.%s ", ns2 && *ns2 ? ns2 : "", il2cpp_class_get_name(k));
        color_out((const float *)((char *)g + U.color));
        Obj *mat = rd(g, U.material);
        out(" mat=%s", mat ? name_of(mat, extra, sizeof extra) : "-");
        if (is_sub(k, U.image)) {
            Obj *sp = rd(g, U.sprite);
            out(" sprite=%s", sp ? name_of(sp, extra, sizeof extra) : "-");
            Obj *tex = sp && U.sprite_tex ? inv(U.sprite_tex, sp, NULL) : NULL;
            if (tex) out(" tex=%s", name_of(tex, extra, sizeof extra));
        } else if (is_sub(k, U.raw)) {
            Obj *tex = rd(g, U.raw_tex);
            out(" tex=%s", tex ? name_of(tex, extra, sizeof extra) : "-");
        } else if (U.tmp && is_sub(k, U.tmp)) {
            out(" font=");
            color_out((const float *)((char *)g + U.tmp_color));
            str_utf8(rd(g, U.tmp_text), extra, 48);
            out(" text=\"%s\"", extra);
        }
        if (rec_get(g)) out(" DARK");
        const float *gr = gradient_of(g);
        if (gr) {
            out(" grad=%d,", rd32((const char *)gr - U.grad_c1, il2cpp_field_offset(U.gradient, "gradientStyle")));
            for (int c = 0; c < 4; c++) color_out(gr + 4 * c);
        }
        Obj *go = inv(U.get_go, g, NULL);
        uint8_t on = 1;
        if (active && go && unbox(active, go, &on, 1) && !on) out(" OFF");
        for (size_t j = 0; j < nsg; j++)
            if (set_go[j] == go) out(" PAL=S%zu", j);
        path_of(g, path, sizeof path);
        out(" | %s\n", path);
    }
}

static void dump_material(Obj *m);

// Everything outside UGUI that can paint a backdrop: camera clear colors, sprites and meshes.
static void dump_scene(void) {
    Cls *cam = il2cpp_find_class("UnityEngine", "Camera"), *ren = il2cpp_find_class("UnityEngine", "Renderer");
    Cls *mat = il2cpp_find_class("UnityEngine", "Material"), *srk = il2cpp_find_class("UnityEngine", "SpriteRenderer");
    if (!cam || !ren || !mat) return;
    Mth *flags = meth(cam, "get_clearFlags", 0), *bg = meth(cam, "get_backgroundColor", 0);
    Mth *shared = meth(ren, "get_sharedMaterial", 0), *shader = meth(mat, "get_shader", 0);
    Mth *scol = srk ? meth(srk, "get_color", 0) : NULL, *ssp = srk ? meth(srk, "get_sprite", 0) : NULL;
    size_t n;
    char path[256], nm[96], sh[96];
    Obj **o = find_all(cam, 0, &n);
    out("\n# cameras: %zu\n", n);
    for (size_t i = 0; i < n; i++) {
        int f = -1;
        float c[4] = {0};
        unbox(flags, o[i], &f, 4);
        unbox(bg, o[i], c, 16);
        path_of(o[i], path, sizeof path);
        out("C clear=%d ", f);
        color_out(c);
        out(" | %s\n", path);
    }
    Obj *done[200];
    int nseen = 0;
    o = find_all(ren, 0, &n);
    out("\n# renderers: %zu\n", n);
    for (size_t i = 0; i < n && i < 1500; i++) {
        Obj *m = inv(shared, o[i], NULL);
        path_of(o[i], path, sizeof path);
        out("R %s mat=%s shader=%s", il2cpp_class_get_name(il2cpp_object_get_class(o[i])), m ? name_of(m, nm, sizeof nm) : "-",
            m ? name_of(inv(shader, m, NULL), sh, sizeof sh) : "-");
        if (srk && is_sub(il2cpp_object_get_class(o[i]), srk)) {
            float c[4] = {0};
            unbox(scol, o[i], c, 16);
            Obj *sp = inv(ssp, o[i], NULL);
            out(" sprite=%s ", sp ? name_of(sp, nm, sizeof nm) : "-");
            color_out(c);
        }
        out(" | %s\n", path);
        int seen = !m;  // each material's properties once
        for (int j = 0; j < nseen && !seen; j++) seen = done[j] == m;
        if (!seen && nseen < 200) dump_material(done[nseen++] = m);
    }
}

// Dump by itself when an object with this name shows up (screens that are hard to stop on): four
// numbered files, about 1.5 s apart.
#define WATCH_DUMPS 4
static char g_watch[96];
static int g_watch_left, g_watch_next;

// Every property of a mesh material: "M name type value".
static void dump_material(Obj *m) {
    Cls *mat = il2cpp_object_get_class(m), *shk = il2cpp_find_class("UnityEngine", "Shader");
    Obj *sh = inv(meth(mat, "get_shader", 0), m, NULL);
    Mth *pname = meth(shk, "GetPropertyName", 1), *ptype = meth(shk, "GetPropertyType", 1);
    Mth *gc = meth_sig(mat, "GetColor", 1, 0, "System.String"), *gv = meth_sig(mat, "GetVector", 1, 0, "System.String"),
        *gf = meth_sig(mat, "GetFloat", 1, 0, "System.String");
    int n = 0;
    if (!sh || !unbox(meth(shk, "GetPropertyCount", 0), sh, &n, 4)) return;
    for (int i = 0; i < n && i < 200; i++) {
        void *pi[1] = {&i};
        char nm[96];
        Obj *name = inv(pname, sh, pi), *t = inv(ptype, sh, pi);
        if (!name || !t) continue;
        int type = *(int *)((char *)t + 0x10);
        void *pn[1] = {name};
        float v[4] = {0};
        str_utf8(name, nm, sizeof nm);
        Obj *b = inv(type == 0 ? gc : type == 1 ? gv : type < 4 ? gf : NULL, m, pn);
        if (!b) continue;
        for (int k = 0; k < (type < 2 ? 4 : 1); k++) v[k] = ((float *)((char *)b + 0x10))[k];
        out("  M %s %s %.3f", nm, type == 0 ? "color" : type == 1 ? "vector" : "float", (double)v[0]);
        if (type < 2) out(" %.3f %.3f %.3f", (double)v[1], (double)v[2], (double)v[3]);
        out("\n");
    }
}

static void run_dump(void) {
    g_fd = open(g_dump_path, 01 | 0100 | 01000, 0644);  // O_WRONLY|O_CREAT|O_TRUNC
    if (g_fd < 0) {
        PS_LOGW("theme: cannot open %s", g_dump_path);
        return;
    }
    dump_palettes();
    dump_graphics();
    dump_scene();
    flush();
    close(g_fd);
    g_fd = -1;
    PS_LOGI("theme: UI dump written to %s (dark %s, %d graphics recolored)", g_dump_path, g_dark_on ? "on" : "off", g_tinted);
}

static void watch_tick(int frame) {
    if (!g_watch_left || frame < g_watch_next) return;
    g_watch_next = frame + 30;
    if (g_watch_left == WATCH_DUMPS) {
        Cls *goc = il2cpp_find_class("UnityEngine", "GameObject");
        void *p[1] = {il2cpp_string_new(g_watch)};
        if (!inv(meth(goc, "Find", 1), NULL, p)) return;
        PS_LOGI("theme: %s appeared", g_watch);
    }
    size_t n = 0;
    while (g_dump_path[n]) n++;
    if (n) g_dump_path[n - 1] = (char)('0' + (WATCH_DUMPS - g_watch_left));  // the path ends in a digit
    g_watch_left--;
    g_watch_next = frame + 90;
    run_dump();
}

// Shows or hides every object with this name, to look at states that are rarely on screen.
static char g_show_name[96];
static int g_show_req;  // 1 = show, 2 = hide

static void run_show(void) {
    Cls *tr = il2cpp_find_class("UnityEngine", "RectTransform"), *goc = il2cpp_find_class("UnityEngine", "GameObject");
    Mth *set = goc ? meth(goc, "SetActive", 1) : NULL;
    size_t n = 0;
    Obj **o = tr ? find_all(tr, 1, &n) : NULL;
    int on = g_show_req == 1, hits = 0;
    char nm[96];
    void *p[1] = {&on};
    for (size_t i = 0; i < n; i++)
        if (str_eq(name_of(o[i], nm, sizeof nm), g_show_name)) inv(set, inv(U.get_go, o[i], NULL), p), hits++;
    PS_LOGI("theme: %s %s (%d objects)", on ? "showed" : "hid", g_show_name, hits);
    g_show_req = 0;
}

// Live tweaks of 3D materials: "object|property|r,g,b,a" (or one float) through a property block set every
// frame; "object|enabled|0" switches the renderer.
static char g_mat_req[256];
static int g_mat_pending;
static struct { Obj *ren, *mpb; } g_tweaks[8];
static int g_ntweaks;

static float parse_float(const char **s) {
    float v = 0, scale = 1, sign = 1;
    if (**s == '-') sign = -1, (*s)++;
    while (**s >= '0' && **s <= '9') v = v * 10 + (float)(*(*s)++ - '0');
    if (**s == '.')
        for ((*s)++; **s >= '0' && **s <= '9';) v += (float)(*(*s)++ - '0') * (scale /= 10);
    return v * sign;
}

static void run_mat(void) {
    char obj[96] = {0}, prop[96] = {0};
    const char *s = g_mat_req;
    for (int i = 0; *s && *s != '|' && i < 95;) obj[i++] = *s++;
    if (*s) s++;
    for (int i = 0; *s && *s != '|' && i < 95;) prop[i++] = *s++;
    if (*s) s++;
    float v[4] = {0};
    int nv = 0;
    while (*s && nv < 4) {
        v[nv++] = parse_float(&s);
        while (*s && *s != ',') s++;
        if (*s) s++;
    }
    g_mat_pending = 0;
    Cls *ren = il2cpp_find_class("UnityEngine", "MeshRenderer"), *mk = il2cpp_find_class("UnityEngine", "MaterialPropertyBlock");
    size_t n;
    Obj **o = find_all(ren, 1, &n);
    char nm[96];
    for (size_t i = 0; i < n; i++) {
        if (!str_eq(name_of(o[i], nm, sizeof nm), obj)) continue;
        if (str_eq(prop, "enabled")) {
            int on = v[0] > 0;
            void *p[1] = {&on};
            inv(meth(ren, "set_enabled", 1), o[i], p);
            continue;
        }
        int t = 0;
        while (t < g_ntweaks && g_tweaks[t].ren != o[i]) t++;
        if (t == g_ntweaks) {
            if (t == 8) t = g_ntweaks = 0;
            g_tweaks[t].ren = o[i];
            g_tweaks[t].mpb = il2cpp_object_new(mk);
            il2cpp_gchandle_new(g_tweaks[t].mpb, 0);
            il2cpp_gchandle_new(o[i], 0);
            inv(meth(mk, ".ctor", 0), g_tweaks[t].mpb, NULL);
            g_ntweaks++;
        }
        void *p[2] = {il2cpp_string_new(prop), v};
        inv(meth_sig(mk, nv > 1 ? "SetColor" : "SetFloat", 2, 0, "System.String"), g_tweaks[t].mpb, p);
        PS_LOGI("theme: %s.%s set", obj, prop);
    }
}

static void tick_mat(void) {
    if (g_mat_pending) run_mat();
    static Mth *set;
    if (g_ntweaks && !set) set = meth(il2cpp_find_class("UnityEngine", "Renderer"), "SetPropertyBlock", 1);
    for (int i = 0; i < g_ntweaks; i++) {
        void *p[1] = {g_tweaks[i].mpb};
        if (rd(g_tweaks[i].ren, U.cached_ptr)) inv(set, g_tweaks[i].ren, p);
    }
}

// ---- 3D backdrops ----

// Pack opening is a 3D scene: a gradient mesh behind the packs and a tinted vignette in front of the
// camera. Both get dark colors through a property block, which leaves the shared material alone. The
// scene's timelines write blocks of their own, so ours is set again every frame.
static const struct { const char *material; struct { const char *name; float v[4]; } props[4]; } BACKDROPS[] = {
    {"PackOpen_Background", {{"_TopColor", {.075f, .088f, .115f, 1}}, {"_TopEmissive", {.10f, .12f, .16f, .035f}},
                             {"_BottomColor", {.130f, .155f, .205f, 1}}, {"_BottomEmissive", {.17f, .21f, .29f, .6f}}}},
    {"PackOpen_3DVignette", {{"_Color", {.03f, .036f, .05f, 1}}}},
};
#define NBACKDROPS (int)(sizeof BACKDROPS / sizeof BACKDROPS[0])
static Obj *g_blocks[NBACKDROPS];
static struct { Obj *ren; void *handle; int kind; } g_backs[8];
static int g_nbacks, g_cameras = -1, g_scan_in;

static void backdrop_scan(void) {
    static Cls *ren;
    static Mth *shared;
    if (!ren) {
        Cls *k = il2cpp_find_class("UnityEngine", "MeshRenderer"), *mk = il2cpp_find_class("UnityEngine", "MaterialPropertyBlock");
        Mth *set = mk ? meth_sig(mk, "SetColor", 2, 0, "System.String") : NULL;
        if (!k || !set) return;
        for (int b = 0; b < NBACKDROPS; b++) {
            Obj *mpb = il2cpp_object_new(mk);
            il2cpp_gchandle_new(mpb, 0);  // kept for the life of the process
            inv(meth(mk, ".ctor", 0), mpb, NULL);
            for (int i = 0; i < 4 && BACKDROPS[b].props[i].name; i++) {
                float v[4];
                for (int c = 0; c < 4; c++) v[c] = BACKDROPS[b].props[i].v[c];
                void *p[2] = {il2cpp_string_new(BACKDROPS[b].props[i].name), v};
                inv(set, mpb, p);
            }
            g_blocks[b] = mpb;
        }
        shared = meth(k, "get_sharedMaterial", 0);
        ren = k;
    }
    size_t n;
    Obj **o = find_all(ren, 1, &n);
    char nm[96];
    for (size_t i = 0; i < n && g_nbacks < 8; i++) {
        int known = 0;
        for (int j = 0; j < g_nbacks; j++) known |= g_backs[j].ren == o[i];
        Obj *m = known ? NULL : inv(shared, o[i], NULL);
        if (!m) continue;
        name_of(m, nm, sizeof nm);
        for (int b = 0; b < NBACKDROPS; b++) {
            if (!str_eq(nm, BACKDROPS[b].material)) continue;
            g_backs[g_nbacks].ren = o[i];
            g_backs[g_nbacks].handle = il2cpp_gchandle_new(o[i], 0);
            g_backs[g_nbacks++].kind = b;
            break;
        }
    }
}

static void tick_backdrops(int on) {
    static Mth *count, *set;
    if (!set) {
        Cls *cam = il2cpp_find_class("UnityEngine", "Camera"), *ren = il2cpp_find_class("UnityEngine", "Renderer");
        if (!cam || !ren || !(count = meth(cam, "get_allCamerasCount", 0)) || !(set = meth(ren, "SetPropertyBlock", 1))) return;
    }
    if (on) {
        // The scene brings its own camera; looking through all renderers is only worth it then.
        int n = 0;
        unbox(count, NULL, &n, 4);
        if (n != g_cameras || --g_scan_in <= 0) {
            g_scan_in = n != g_cameras ? 5 : 120;
            g_cameras = n;
            backdrop_scan();
        }
    }
    for (int i = 0; i < g_nbacks; i++) {
        void *p[1] = {on ? g_blocks[g_backs[i].kind] : NULL};
        int alive = rd(g_backs[i].ren, U.cached_ptr) != NULL;
        if (alive) inv(set, g_backs[i].ren, p);
        if (!alive || !on) {
            il2cpp_gchandle_free(g_backs[i].handle);
            g_backs[i--] = g_backs[--g_nbacks];
        }
    }
    if (!on) g_cameras = -1;
}

// ---- main-thread tick ----

static int g_last_frame = -1, g_busy;

// Some Time getters (realtimeSinceStartup) may be read off the main thread; Unity's main thread
// is named "UnityMain".
static int g_main_tid;

static int on_main_thread(void) {
    int tid = gettid();
    if (tid == g_main_tid) return 1;
    if (g_main_tid) return 0;
    char name[17] = {0};
    prctl(16 /* PR_GET_NAME */, name);
    if (!str_eq(name, "UnityMain")) return 0;
    g_main_tid = tid;
    return 1;
}

HIDDEN void theme_tick(void) {
    if (!on_main_thread()) return;
    int frame = ps_frame();
    if (frame == g_last_frame || g_busy) return;
    g_last_frame = frame;
    g_busy = 1;  // managed calls below may read Time again
    if (resolve()) {
        if (g_dump_req) {
            g_dump_req = 0;
            run_dump();
        }
        watch_tick(frame);
        if (g_show_req) run_show();
        int want = g_dark_want;
        if (want || g_dark_on) tick_backdrops(want);
        tick_mat();
        if (want) {
            void *dict = palette_dict();
            if (dict && rd32(dict, U.dict_count) > 0 &&
                (dict != g_pal_dict || rd32(dict, U.dict_count) != g_pal_size)) {
                if (dict == g_pal_dict) palette_restore();  // palettes were added: redo from the originals
                else g_npal = 0;                            // new dictionary: the old colors went with the old one
                palette_darken(dict);
                palette_resync(dict);
            }
            g_sprite_budget = 6;
            g_tinted += for_each_graphic(darken_graphic);
            if (!g_dark_on) PS_LOGI("theme: dark on");
            g_dark_on = 1;
        } else if (g_dark_on) {
            int n = for_each_graphic(restore_graphic);
            memset(g_recs, 0, sizeof g_recs);
            g_nrecs = 0;
            void *dict = g_pal_dict;
            palette_restore();
            if (dict) palette_resync(dict);
            PS_LOGI("theme: dark off, %d graphics restored", n);
            g_dark_on = 0;
            g_tinted = 0;
        }
    } else {
        g_dump_req = 0;
    }
    if (!g_dark_on && !g_watch_left) {  // idle: stop ticking, unless Java asked for something meanwhile
        __atomic_store_n(&g_theme_active, 0, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&g_dark_want, __ATOMIC_SEQ_CST) || __atomic_load_n(&g_dump_req, __ATOMIC_SEQ_CST))
            __atomic_store_n(&g_theme_active, 1, __ATOMIC_SEQ_CST);
    }
    g_busy = 0;
}

EXPORT void JNICALL Java_com_trydent_pocketspeed_Native_setDark(JNIEnv *env, jclass cls, jboolean on) {
    (void)env, (void)cls;
    __atomic_store_n(&g_dark_want, on ? 1 : 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_theme_active, 1, __ATOMIC_SEQ_CST);
}

EXPORT void JNICALL Java_com_trydent_pocketspeed_Native_dumpUi(JNIEnv *env, jclass cls, jstring jpath) {
    (void)cls;
    const char *p = (*env)->GetStringUTFChars(env, jpath, NULL);
    size_t i = 0;
    for (; p[i] && i < sizeof g_dump_path - 1; i++) g_dump_path[i] = p[i];
    g_dump_path[i] = 0;
    (*env)->ReleaseStringUTFChars(env, jpath, p);
    __atomic_store_n(&g_dump_req, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_theme_active, 1, __ATOMIC_SEQ_CST);
}

EXPORT void JNICALL Java_com_trydent_pocketspeed_Native_watchUi(JNIEnv *env, jclass cls, jstring jname, jstring jpath) {
    (void)cls;
    g_watch_left = 0;
    const char *n = (*env)->GetStringUTFChars(env, jname, NULL), *p = (*env)->GetStringUTFChars(env, jpath, NULL);
    size_t i = 0;
    for (; n[i] && i < sizeof g_watch - 1; i++) g_watch[i] = n[i];
    g_watch[i] = 0;
    for (i = 0; p[i] && i < sizeof g_dump_path - 1; i++) g_dump_path[i] = p[i];
    g_dump_path[i] = 0;
    (*env)->ReleaseStringUTFChars(env, jname, n);
    (*env)->ReleaseStringUTFChars(env, jpath, p);
    __atomic_store_n(&g_watch_left, WATCH_DUMPS, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_theme_active, 1, __ATOMIC_SEQ_CST);
}

EXPORT void JNICALL Java_com_trydent_pocketspeed_Native_showUi(JNIEnv *env, jclass cls, jstring jname, jboolean on) {
    (void)cls;
    const char *n = (*env)->GetStringUTFChars(env, jname, NULL);
    size_t i = 0;
    for (; n[i] && i < sizeof g_show_name - 1; i++) g_show_name[i] = n[i];
    g_show_name[i] = 0;
    (*env)->ReleaseStringUTFChars(env, jname, n);
    __atomic_store_n(&g_show_req, on ? 1 : 2, __ATOMIC_SEQ_CST);
}

EXPORT void JNICALL Java_com_trydent_pocketspeed_Native_tweakMaterial(JNIEnv *env, jclass cls, jstring jreq) {
    (void)cls;
    const char *n = (*env)->GetStringUTFChars(env, jreq, NULL);
    size_t i = 0;
    for (; n[i] && i < sizeof g_mat_req - 1; i++) g_mat_req[i] = n[i];
    g_mat_req[i] = 0;
    (*env)->ReleaseStringUTFChars(env, jreq, n);
    __atomic_store_n(&g_mat_pending, 1, __ATOMIC_SEQ_CST);
}
