// il2cpp runtime API, resolved from libil2cpp.so's exports at runtime (see il2cpp_api.c).
#pragma once

#include <stddef.h>
#include <stdint.h>

#define HIDDEN __attribute__((visibility("hidden")))
#define EXPORT __attribute__((visibility("default")))

typedef void Dom, Asm, Img, Cls, Fld, Mth, Typ, Thr, Obj;

#define IL2CPP_API_LIST(X) \
    X(Dom *, il2cpp_domain_get, (void)) \
    X(Thr *, il2cpp_thread_attach, (Dom *)) \
    X(void, il2cpp_thread_detach, (Thr *)) \
    X(Asm **, il2cpp_domain_get_assemblies, (Dom *, size_t *)) \
    X(Img *, il2cpp_assembly_get_image, (Asm *)) \
    X(const char *, il2cpp_image_get_name, (Img *)) \
    X(size_t, il2cpp_image_get_class_count, (Img *)) \
    X(Cls *, il2cpp_image_get_class, (Img *, size_t)) \
    X(Cls *, il2cpp_class_from_name, (Img *, const char *, const char *)) \
    X(const char *, il2cpp_class_get_name, (Cls *)) \
    X(const char *, il2cpp_class_get_namespace, (Cls *)) \
    X(Cls *, il2cpp_class_get_parent, (Cls *)) \
    X(Cls *, il2cpp_class_get_declaring_type, (Cls *)) \
    X(int, il2cpp_class_get_flags, (Cls *)) \
    X(int, il2cpp_class_is_enum, (Cls *)) \
    X(int, il2cpp_class_is_valuetype, (Cls *)) \
    X(Cls *, il2cpp_class_get_interfaces, (Cls *, void **)) \
    X(Fld *, il2cpp_class_get_fields, (Cls *, void **)) \
    X(Mth *, il2cpp_class_get_methods, (Cls *, void **)) \
    X(Fld *, il2cpp_class_get_field_from_name, (Cls *, const char *)) \
    X(Mth *, il2cpp_class_get_method_from_name, (Cls *, const char *, int)) \
    X(const char *, il2cpp_field_get_name, (Fld *)) \
    X(size_t, il2cpp_field_get_offset, (Fld *)) \
    X(Typ *, il2cpp_field_get_type, (Fld *)) \
    X(int, il2cpp_field_get_flags, (Fld *)) \
    X(void, il2cpp_field_static_get_value, (Fld *, void *)) \
    X(const char *, il2cpp_method_get_name, (Mth *)) \
    X(uint32_t, il2cpp_method_get_param_count, (Mth *)) \
    X(Typ *, il2cpp_method_get_param, (Mth *, uint32_t)) \
    X(const char *, il2cpp_method_get_param_name, (Mth *, uint32_t)) \
    X(Typ *, il2cpp_method_get_return_type, (Mth *)) \
    X(uint32_t, il2cpp_method_get_flags, (Mth *, uint32_t *)) \
    X(char *, il2cpp_type_get_name, (Typ *)) \
    X(Cls *, il2cpp_object_get_class, (Obj *)) \
    X(Mth *, il2cpp_object_get_virtual_method, (Obj *, Mth *)) \
    X(Obj *, il2cpp_runtime_invoke, (Mth *, void *, void **, Obj **)) \
    X(void, il2cpp_runtime_class_init, (Cls *)) \
    X(Typ *, il2cpp_class_get_type, (Cls *)) \
    X(Obj *, il2cpp_type_get_object, (Typ *)) \
    X(Obj *, il2cpp_object_new, (Cls *)) \
    X(Obj *, il2cpp_string_new, (const char *)) \
    X(void *, il2cpp_gchandle_new, (Obj *, int)) \
    X(void, il2cpp_gchandle_free, (void *)) \
    X(void, il2cpp_free, (void *))

#define IL2CPP_DECLARE(ret, name, args) extern ret (*name) args;
IL2CPP_API_LIST(IL2CPP_DECLARE)
#undef IL2CPP_DECLARE

/** Resolves the API once; returns 0 if anything is missing. */
HIDDEN int il2cpp_api_resolve(void);

/** First class with this namespace and name in any loaded assembly. */
HIDDEN Cls *il2cpp_find_class(const char *ns, const char *name);

/** Instance field offset (from the object start), or -1. */
HIDDEN int il2cpp_field_offset(Cls *k, const char *field);

HIDDEN void *find_export(const char *lib, const char *sym);
HIDDEN uintptr_t find_base(const char *lib);

extern int __android_log_print(int prio, const char *tag, const char *fmt, ...);
#define PS_LOGI(...) __android_log_print(4, "PocketSpeed", __VA_ARGS__)
#define PS_LOGW(...) __android_log_print(5, "PocketSpeed", __VA_ARGS__)
