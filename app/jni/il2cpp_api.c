#include "il2cpp_api.h"

#define IL2CPP_DEFINE(ret, name, args) ret (*name) args;
IL2CPP_API_LIST(IL2CPP_DEFINE)
#undef IL2CPP_DEFINE

static int g_resolved;  // 0 = not yet, 1 = ok, -1 = missing exports

HIDDEN int il2cpp_api_resolve(void) {
    if (g_resolved) return g_resolved > 0;
    int ok = 1;
#define IL2CPP_RESOLVE(ret, name, args) \
    if (!(name = (ret (*) args)find_export("libil2cpp.so", #name))) { PS_LOGW("missing %s", #name); ok = 0; }
    IL2CPP_API_LIST(IL2CPP_RESOLVE)
#undef IL2CPP_RESOLVE
    g_resolved = ok ? 1 : -1;
    return ok;
}

HIDDEN Cls *il2cpp_find_class(const char *ns, const char *name) {
    size_t n = 0;
    Asm **asms = il2cpp_domain_get_assemblies(il2cpp_domain_get(), &n);
    for (size_t i = 0; i < n; i++) {
        Cls *k = il2cpp_class_from_name(il2cpp_assembly_get_image(asms[i]), ns, name);
        if (k) return k;
    }
    PS_LOGW("class %s.%s not found", ns, name);
    return NULL;
}

HIDDEN int il2cpp_field_offset(Cls *k, const char *field) {
    Fld *f = k ? il2cpp_class_get_field_from_name(k, field) : NULL;
    if (!f) {
        PS_LOGW("field %s.%s not found", k ? il2cpp_class_get_name(k) : "?", field);
        return -1;
    }
    return (int)il2cpp_field_get_offset(f);
}
