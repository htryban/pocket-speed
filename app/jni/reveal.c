// Battle reveal: in solo battles against the CPU, shows your deck's draw order and the CPU's hand.
//
// Solo battles run their game engine on the phone: SoloBattleClient -> LocalBattleClient ->
// LocalBattleServer holds the full game (both decks and hands). We hook SoloBattleClient.OnUpdate
// (Unity's main thread, every frame of a solo battle) and read the state after the game's own
// update. Only SoloBattleClient is hooked: versus battles use BattlePvPClient (state lives on the
// server), and ranked matches against AI use RankMatchPvEClient, which is deliberately left alone.
//
// Everything is looked up by name through the il2cpp API, so plain field reordering in a game
// update doesn't break it; a renamed class or field just disables the feature (logged).

#include <jni.h>

#include "il2cpp_api.h"

extern void *memcpy(void *dst, const void *src, size_t n);
extern int strcmp(const char *a, const char *b);

#define MAX_CARDS 64
#define TEXT_MAX 4096

static struct {
    Cls *solo, *lclient, *server, *store, *players, *player, *card, *entity, *label_file;
    int solo_client, lc_server, lc_self, lc_data, srv_game, gc_store, st_players, pl1, pl2;
    int p_id, p_hand, p_lib, hand_cards, lib_cards, card_master;
    int list_items, list_size;  // List<T>, resolved from the first list seen
    int ent_common, ent_name, common_msid, name_value;
    Mth *get_card_data, *try_get, *resolve;
} R;

static volatile int g_state;  // 0 = not tried, 1 = hooked, -1 = unavailable
static volatile int g_enabled = 1;
static void (*orig_OnUpdate)(void *self, const void *method);

// ---- snapshot shared with Java (seqlock: odd = being written) ----

static char g_text[TEXT_MAX];
static volatile uint32_t g_seq;     // bumped on every write
static volatile uint32_t g_frames;  // OnUpdate calls seen (Java uses it to notice the battle ended)

// ---- memory helpers ----

static void *rd(const void *p, int off) { return p && off >= 0 ? *(void *const *)((const char *)p + off) : NULL; }
static int rd32(const void *p, int off) { return p && off >= 0 ? *(const int *)((const char *)p + off) : -1; }
static int is_a(const void *obj, Cls *k) { return obj && k && *(Cls *const *)obj == k; }

static size_t str_utf8(const void *s, char *out, size_t cap) {  // System.String -> UTF-8
    size_t n = 0;
    if (s && cap) {
        int len = *(const int *)((const char *)s + 0x10);
        const uint16_t *c = (const uint16_t *)((const char *)s + 0x14);
        for (int i = 0; i < len && len < 4096; i++) {
            uint32_t u = c[i];
            if (u >= 0xd800 && u < 0xe000) u = '?';  // no surrogates in card names; keep JNI happy
            size_t need = u < 0x80 ? 1 : u < 0x800 ? 2 : 3;
            if (n + need >= cap) break;
            if (need == 1) out[n++] = (char)u;
            else if (need == 2) { out[n++] = (char)(0xc0 | (u >> 6)); out[n++] = (char)(0x80 | (u & 0x3f)); }
            else { out[n++] = (char)(0xe0 | (u >> 12)); out[n++] = (char)(0x80 | ((u >> 6) & 0x3f)); out[n++] = (char)(0x80 | (u & 0x3f)); }
        }
    }
    if (cap) out[n] = 0;
    return n;
}

static int list_items(void *list, void ***items) {  // List<T> -> (items, count)
    if (!list) return 0;
    if (!R.list_size) {
        Cls *k = il2cpp_object_get_class(list);
        R.list_items = il2cpp_field_offset(k, "_items");
        R.list_size = il2cpp_field_offset(k, "_size");
        if (R.list_items < 0 || R.list_size < 0) R.list_size = -1;
    }
    if (R.list_size < 0) return 0;
    char *arr = rd(list, R.list_items);
    int size = rd32(list, R.list_size);
    if (!arr || size < 0 || size > MAX_CARDS || (size_t)size > *(size_t *)(arr + 0x18)) return 0;
    *items = (void **)(arr + 0x20);
    return size;
}

// ---- card names ----

struct name_entry { char id[48]; char name[80]; };
static struct name_entry g_names[256];
static int g_nnames;

static Obj *invoke(Mth *m, void *obj, void **params) {
    Obj *exc = NULL;
    Obj *r = m ? il2cpp_runtime_invoke(m, obj, params, &exc) : NULL;
    return exc ? NULL : r;
}

static Mth *virt(Obj *obj, Mth *m) { return obj && m ? il2cpp_object_get_virtual_method(obj, m) : NULL; }

static void *label_file(void) {  // MasterLabelFile.CardCharacterName (a LocFileName wrapping a string)
    static void *file;
    static int tried;
    if (!tried && R.label_file) {
        tried = 1;
        Fld *f = il2cpp_class_get_field_from_name(R.label_file, "CardCharacterName");
        if (f) {
            il2cpp_runtime_class_init(R.label_file);
            il2cpp_field_static_get_value(f, &file);
        }
    }
    return file;
}

/** Display name of a card; `mid` points at its MasterCardId struct (string Value first). */
static const char *card_name(void *mid, Obj *data_ctx) {
    char id[48];
    str_utf8(*(void **)mid, id, sizeof id);
    for (int i = 0; i < g_nnames; i++)
        if (!strcmp(g_names[i].id, id)) return g_names[i].name;

    char cname[80] = "", msid[80] = "", loc[80] = "";
    Obj *repo = invoke(virt(data_ctx, R.get_card_data), data_ctx, NULL);
    void *entity = NULL;
    void *args[2] = { mid, &entity };
    Obj *found = invoke(virt(repo, R.try_get), repo, args);
    if (found && *(uint8_t *)((char *)found + 0x10) && is_a(entity, R.entity)) {
        void *common = rd(entity, R.ent_common), *names = rd(entity, R.ent_name);
        void *msid_str = rd(common, R.common_msid);
        str_utf8(rd(names, R.name_value), cname, sizeof cname);
        str_utf8(msid_str, msid, sizeof msid);
        void *file = label_file();
        if (file && msid_str && R.resolve) {
            void *label[2] = { file, msid_str };  // LocalizationLabel { _fileName, _labelValue }
            void *rargs[2] = { label, NULL };
            str_utf8(invoke(R.resolve, NULL, rargs), loc, sizeof loc);
        }
    }
    const char *best = loc[0] && strcmp(loc, msid) ? loc : cname[0] ? cname : id;
    if (g_nnames == (int)(sizeof g_names / sizeof g_names[0])) g_nnames = 0;  // full: start over
    struct name_entry *e = &g_names[g_nnames++];
    memcpy(e->id, id, sizeof e->id);
    size_t n = 0;
    while (best[n] && n < sizeof e->name - 1) { e->name[n] = best[n]; n++; }
    e->name[n] = 0;
    return e->name;
}

// ---- snapshot ----

static size_t put(char *buf, size_t n, const char *s) {
    while (*s && n < TEXT_MAX - 2) buf[n++] = *s++;
    buf[n] = 0;
    return n;
}

static size_t put_cards(char *buf, size_t n, const char *tag, void *list, Obj *data_ctx) {
    void **items = NULL;
    int count = list_items(list, &items);
    n = put(buf, n, tag);
    for (int i = 0; i < count; i++) {
        void *card = items[i];
        n = put(buf, n, "\t");
        n = put(buf, n, is_a(card, R.card) ? card_name((char *)card + R.card_master, data_ctx) : "?");
    }
    return put(buf, n, "\n");
}

static void snapshot(void *solo) {
    void *local = rd(solo, R.solo_client);
    if (!is_a(local, R.lclient)) return;
    void *server = rd(local, R.lc_server);
    if (!is_a(server, R.server)) return;
    int self_id = rd32(local, R.lc_self);
    Obj *data_ctx = rd(local, R.lc_data);
    void *store = rd(server, R.srv_game + R.gc_store - 0x10);  // GameContext is inlined in the server
    void *players = is_a(store, R.store) ? rd(store, R.st_players) : NULL;
    if (!is_a(players, R.players)) return;
    void *p1 = rd(players, R.pl1), *p2 = rd(players, R.pl2);
    if (!is_a(p1, R.player) || !is_a(p2, R.player)) return;
    void *me = rd32(p1, R.p_id) == self_id ? p1 : rd32(p2, R.p_id) == self_id ? p2 : NULL;
    if (!me) return;
    void *cpu = me == p1 ? p2 : p1;

    static char buf[TEXT_MAX];
    size_t n = 0;
    n = put_cards(buf, n, "deck", rd(rd(me, R.p_lib), R.lib_cards), data_ctx);
    n = put_cards(buf, n, "cpu", rd(rd(cpu, R.p_hand), R.hand_cards), data_ctx);
    n = put_cards(buf, n, "cpudeck", rd(rd(cpu, R.p_lib), R.lib_cards), data_ctx);

    int changed = 0;
    for (size_t i = 0; i <= n; i++)
        if (buf[i] != g_text[i]) { changed = 1; break; }
    __atomic_add_fetch(&g_seq, 1, __ATOMIC_ACQ_REL);  // odd: writing
    if (changed) memcpy(g_text, buf, n + 1);
    __atomic_add_fetch(&g_seq, 1, __ATOMIC_ACQ_REL);  // even: done
}

static void my_OnUpdate(void *self, const void *method) {
    orig_OnUpdate(self, method);
    uint32_t f = __atomic_add_fetch(&g_frames, 1, __ATOMIC_RELAXED);
    if (g_enabled && f % 6 == 1) snapshot(self);  // ~10 times a second
}

// ---- setup (Unity main thread, from the Time getters, once il2cpp is up) ----

/**
 * Points every vtable entry of `m` in class `k` at `replacement`. Il2CppClass ends with its
 * vtable, an array of VirtualInvokeData { methodPtr, MethodInfo* }; we look for entries naming
 * `m` instead of hardcoding the struct layout. Returns the number of entries changed.
 */
static int patch_vtable(Cls *k, Mth *m, void *replacement, void **orig) {
    void *ptr = *(void **)m;                 // MethodInfo::methodPointer
    void *vptr = *((void **)m + 1);          // MethodInfo::virtualMethodPointer (same for classes)
    il2cpp_runtime_class_init(k);            // vtable is filled in by Class::Init
    uintptr_t *w = (uintptr_t *)k;
    int n = 0;
    for (int i = 0; i < 0x800 / 8 - 1; i++) {
        if ((w[i] == (uintptr_t)ptr || w[i] == (uintptr_t)vptr) && w[i + 1] == (uintptr_t)m) {
            *orig = (void *)w[i];
            __atomic_store_n(&w[i], (uintptr_t)replacement, __ATOMIC_RELEASE);
            n++;
        }
    }
    return n;
}

HIDDEN void reveal_init(void) {
    if (g_state) return;
    g_state = -1;
    if (!il2cpp_api_resolve()) return;

    const char *bei = "Lettuce.Infrastructure.BattleEngineIntegration", *st = "Lettuce.BattleEngine.Store",
               *data = "Lettuce.BattleEngine.Data";
    R.solo = il2cpp_find_class("Lettuce.Presentation.Page.BattleSolo", "SoloBattleClient");
    R.lclient = il2cpp_find_class(bei, "LocalBattleClient");
    R.server = il2cpp_find_class(bei, "LocalBattleServer");
    Cls *game = il2cpp_find_class("Lettuce.BattleEngine", "GameContext");
    R.store = il2cpp_find_class(st, "Store");
    R.players = il2cpp_find_class(st, "Players");
    R.player = il2cpp_find_class(st, "Player");
    Cls *hand = il2cpp_find_class(st, "Hand"), *lib = il2cpp_find_class(st, "Library");
    R.card = il2cpp_find_class(st, "Card");
    Cls *mcid = il2cpp_find_class("Lettuce.BattleEngine.Value", "MasterCardId");
    Cls *idc = il2cpp_find_class(data, "IDataContext"), *repo = il2cpp_find_class(data, "ICardDataRepository");
    R.entity = il2cpp_find_class(data, "CardDataEntity");
    Cls *common = il2cpp_find_class(data, "CommonDataModule"), *names = il2cpp_find_class(data, "NameDataModule");
    Cls *cardname = il2cpp_find_class("Lettuce.BattleEngine.Value", "CardName");
    Cls *labelx = il2cpp_find_class("Lettuce.Infrastructure.Localization", "LocalizationLabelExtension");
    R.label_file = il2cpp_find_class("Lettuce.Infrastructure.Impl.Localize", "MasterLabelFile");

    R.solo_client = il2cpp_field_offset(R.solo, "_client");
    R.lc_server = il2cpp_field_offset(R.lclient, "_server");
    R.lc_self = il2cpp_field_offset(R.lclient, "_selfPlayerId");  // PlayerId { int Value }
    R.lc_data = il2cpp_field_offset(R.lclient, "_dataContext");
    R.srv_game = il2cpp_field_offset(R.server, "<Game>k__BackingField");
    R.gc_store = il2cpp_field_offset(game, "Store");
    R.st_players = il2cpp_field_offset(R.store, "<Players>k__BackingField");
    R.pl1 = il2cpp_field_offset(R.players, "<Player1>k__BackingField");
    R.pl2 = il2cpp_field_offset(R.players, "<Player2>k__BackingField");
    R.p_id = il2cpp_field_offset(R.player, "<Id>k__BackingField");
    R.p_hand = il2cpp_field_offset(R.player, "<Hand>k__BackingField");
    R.p_lib = il2cpp_field_offset(R.player, "<Library>k__BackingField");
    R.hand_cards = il2cpp_field_offset(hand, "<Cards>k__BackingField");
    R.lib_cards = il2cpp_field_offset(lib, "<Cards>k__BackingField");
    R.card_master = il2cpp_field_offset(R.card, "<MasterCardId>k__BackingField");
    int mcid_value = il2cpp_field_offset(mcid, "Value");
    R.ent_common = il2cpp_field_offset(R.entity, "<CommonData>k__BackingField");
    R.ent_name = il2cpp_field_offset(R.entity, "<NameData>k__BackingField");
    R.common_msid = il2cpp_field_offset(common, "<DisplayNameMSID>k__BackingField");
    int name_field = il2cpp_field_offset(names, "<Name>k__BackingField"), name_str = il2cpp_field_offset(cardname, "Value");
    R.name_value = name_field >= 0 && name_str >= 0x10 ? name_field + name_str - 0x10 : -1;  // CardName { string Value }
    R.get_card_data = idc ? il2cpp_class_get_method_from_name(idc, "get_CardData", 0) : NULL;
    R.try_get = repo ? il2cpp_class_get_method_from_name(repo, "TryGet", 2) : NULL;
    R.resolve = labelx ? il2cpp_class_get_method_from_name(labelx, "Resolve", 2) : NULL;

    // The state walk needs all of these; names fall back to the card id when lookups are missing.
    if (!R.solo || !R.lclient || !R.server || !R.store || !R.players || !R.player || !R.card ||
        R.solo_client < 0 || R.lc_server < 0 || R.lc_self < 0 || R.srv_game < 0 || R.gc_store < 0 ||
        R.st_players < 0 || R.pl1 < 0 || R.pl2 < 0 || R.p_id < 0 || R.p_hand < 0 || R.p_lib < 0 ||
        R.hand_cards < 0 || R.lib_cards < 0 || R.card_master < 0 || mcid_value != 0x10) {
        PS_LOGW("reveal: game layout changed; battle reveal disabled");
        return;
    }
    // The game checks its own code for patches (an inline hook crashes it seconds later), so
    // instead of patching code, swap OnUpdate's entry in SoloBattleClient's vtable. The game
    // calls OnUpdate through IBattleClient, which dispatches through that table.
    Mth *upd = il2cpp_class_get_method_from_name(R.solo, "OnUpdate", 0);
    int n = upd ? patch_vtable(R.solo, upd, (void *)my_OnUpdate, (void **)&orig_OnUpdate) : 0;
    if (!n) {
        PS_LOGW("reveal: SoloBattleClient.OnUpdate not found in its vtable");
        return;
    }
    PS_LOGI("reveal: SoloBattleClient.OnUpdate (+0x%lx) wrapped in %d vtable slot%s",
            (unsigned long)((uintptr_t)orig_OnUpdate - find_base("libil2cpp.so")), n, n == 1 ? "" : "s");
    g_state = 1;
}

// ---- JNI (com.trydent.pocketspeed.Native) ----

EXPORT void JNICALL Java_com_trydent_pocketspeed_Native_setReveal(JNIEnv *env, jclass cls, jboolean on) {
    (void)env; (void)cls;
    g_enabled = on;
}

/** Number of solo-battle frames seen; stops changing when no solo battle is running. */
EXPORT jint JNICALL Java_com_trydent_pocketspeed_Native_revealFrames(JNIEnv *env, jclass cls) {
    (void)env; (void)cls;
    return (jint)__atomic_load_n(&g_frames, __ATOMIC_RELAXED);
}

/** "deck\t...\ncpu\t...\ncpudeck\t...\n", or null before the first snapshot. */
EXPORT jstring JNICALL Java_com_trydent_pocketspeed_Native_revealText(JNIEnv *env, jclass cls) {
    (void)cls;
    static char copy[TEXT_MAX];
    for (int tries = 0; tries < 100; tries++) {
        uint32_t s1 = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
        if (s1 & 1) continue;
        memcpy(copy, g_text, TEXT_MAX);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&g_seq, __ATOMIC_RELAXED) == s1) {
            copy[TEXT_MAX - 1] = 0;
            return copy[0] ? (*env)->NewStringUTF(env, copy) : NULL;
        }
    }
    return NULL;
}
