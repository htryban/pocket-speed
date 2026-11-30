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
enum { S_OTHER, S_PANEL, S_RAISED, S_ART };

static int sprite_kind(Obj *sp) {
    int v;
    if (obj_cache_get(g_sprites, sp, &v)) return v;
    char nm[96];
    Obj *tex = U.sprite_tex ? inv(U.sprite_tex, sp, NULL) : NULL;
    if (tex && contains(name_of(tex, nm, sizeof nm), "_image")) {
        v = S_ART;  // illustrations ("home_img_battle_bg") live in "*_image" atlases
    } else {
        name_of(sp, nm, sizeof nm);
        v = contains(nm, "_tab_") ? S_RAISED
            : contains(nm, "base") || contains(nm, "_bg") || contains(nm, "bg_") || contains(nm, "neumorphism") ||
                    contains(nm, "inner_shadow") || contains(nm, "dent_light")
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
    v = contains(nm, "select") ? S_RAISED : contains(nm, "base") || contains(nm, "bg") ? S_PANEL : S_OTHER;
    obj_cache_put(g_gonames, &g_ngonames, g, v);
    return v;
}

static struct obj_ent g_materials[OBJ_SLOTS];
static int g_nmaterials;

// Effect materials that still draw the sprite times its color: the holo shine gradients laid
// over panels. Others (badge fills, blurs, card render materials) are left alone.
static int material_tintable(Obj *mat) {
    int v;
    if (obj_cache_get(g_materials, mat, &v)) return v;
    char nm[96];
    v = contains(name_of(mat, nm, sizeof nm), "HoloGraphic");
    obj_cache_put(g_materials, &g_nmaterials, mat, v);
    return v;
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
    if (mat && !material_tintable(mat)) return restore_graphic(g);  // e.g. a badge got its fill after we tinted it
    if (!light_neutral(c)) return 0;
    const float *tint;
    if (kind == K_IMAGE) {
        Obj *sp = rd(g, U.sprite);
        int sk = sp ? sprite_kind(sp) : S_OTHER;
        if (sk == S_OTHER && sp) sk = object_kind(g);
        if (!sp) tint = BG_TINT;  // plain white rectangle: a page background
        else if (sk == S_PANEL) tint = PANEL_TINT;
        else if (sk == S_RAISED) tint = RAISED_TINT;
        else return 0;
    } else {
        if (rd(g, U.raw_tex)) return restore_graphic(g);  // e.g. a blurred screen snapshot arrived after we tinted it
        tint = BG_TINT;
    }
    float d[4] = {c[0] * tint[0], c[1] * tint[1], c[2] * tint[2], c[3]};
    rec_put(g, c, d);
    set_color(g, kind, d);
    return 1;
}

static int restore_graphic(Obj *g) {
    struct rec *r = g_nrecs ? rec_get(g) : NULL;
    if (!r) return 0;
    int kind = class_kind(il2cpp_object_get_class(g));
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
    Obj **setters = find_all(U.setter, 0, &ns);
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
    Obj **gs = find_all(U.graphic, 0, &ng);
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
        Obj *go = inv(U.get_go, g, NULL);
        for (size_t j = 0; j < nsg; j++)
            if (set_go[j] == go) out(" PAL=S%zu", j);
        path_of(g, path, sizeof path);
        out(" | %s\n", path);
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
    flush();
    close(g_fd);
    g_fd = -1;
    PS_LOGI("theme: UI dump written to %s (dark %s, %d graphics recolored)", g_dump_path, g_dark_on ? "on" : "off", g_tinted);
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
        int want = g_dark_want;
        if (want) {
            void *dict = palette_dict();
            if (dict && rd32(dict, U.dict_count) > 0 &&
                (dict != g_pal_dict || rd32(dict, U.dict_count) != g_pal_size)) {
                if (dict == g_pal_dict) palette_restore();  // palettes were added: redo from the originals
                else g_npal = 0;                            // new dictionary: the old colors went with the old one
                palette_darken(dict);
                palette_resync(dict);
            }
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
    if (!g_dark_on) {  // idle: stop ticking, unless Java asked for something meanwhile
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
