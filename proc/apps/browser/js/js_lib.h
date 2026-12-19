#pragma once
// Internals of the built-in library (js_lib*.c): native function ids and
// the helpers every part uses. A native is a number (js_native.id): ring3
// images carry no relocations, so there is no table of function pointers -
// js_native_call() dispatches by id range to each part's switch.

#include "js_rt.h"

#pragma GCC visibility push(hidden)

#define OBJ(v) ((js_object*) jsv_ptr(v))
#define ARG(i) ((i) < argc ? argv[i] : JSV_UNDEF)

static inline jsv mk_obj(void* o) {
    return JSV_MK(JSV_TAG_OBJ, (uintptr_t) o);
}

// id ranges: each part handles its own
enum {
    NF_CORE = 0,       // js_lib.c: Object, Function, Error, Boolean, Symbol, Reflect, globals
    NF_ARRAY = 200,    // js_lib_array.c
    NF_STRING = 400,   // js_lib_string.c
    NF_NUMBER = 600,   // js_lib_number.c: Number, Math
    NF_JSON = 800,     // js_lib_json.c
    NF_REGEXP = 1000,  // js_lib_regexp.c: RegExp, String match / matchAll / search
    NF_DATE = 1200,    // js_lib_date.c
    NF_PROMISE = 1300, // js_lib_promise.c: Promise, AggregateError, await's reactions
    NF_MAP = 1400,     // js_lib_map.c: Map, Set, WeakMap, WeakSet
    NF_TYPED = 1500,   // js_lib_typed.c: ArrayBuffer, typed arrays, DataView
    NF_ITER = 1700,    // js_lib_iter.c: Iterator, the iterator helpers
    NF_PROXY = 1800,   // js_proxy.c: Proxy
    NF_MODULE = 1900,  // js_module.c: the reactions of module evaluation and import()
    NF_DISPOSE = 2000, // js_lib_dispose.c: SuppressedError, DisposableStack, AsyncDisposableStack
    NF_END = 2100,
    NF_HOST = 0x4000,  // the embedder's natives: vm->host_call
};

// js_lib.c helpers
jsv lib_atom(js_vm* vm, const char* s);
jsv lib_fn(js_vm* vm, js_object* target, const char* name, uint32_t id, uint32_t length);  // a method: writable, configurable
jsv lib_fn_key(js_vm* vm, js_object* target, jsv key, const char* name, uint32_t id, uint32_t length, uint32_t attrs);
bool lib_val(js_vm* vm, js_object* target, const char* name, jsv v, uint32_t attrs);
bool lib_getter(js_vm* vm, js_object* target, jsv key, const char* name, uint32_t id);
// A constructor named `name` for vm->proto[slot] (prototype / constructor
// linked), stored in vm->ctor[slot] and defined on the global object.
js_object* lib_ctor(js_vm* vm, const char* name, uint32_t id, uint32_t length, int slot);
int lib_type_error(js_vm* vm, const char* msg);
int lib_oom(js_vm* vm);
// array helpers
int lib_length(js_vm* vm, jsv o, double* out);                 // ToLength(Get(o, "length"))
int lib_get_index(js_vm* vm, jsv o, double i, jsv* out);       // Get(o, ToString(i))
int lib_set_index(js_vm* vm, jsv o, double i, jsv v);          // Set(o, ToString(i), v, true)
int lib_has_index(js_vm* vm, jsv o, double i);                 // HasProperty
int lib_delete_index(js_vm* vm, jsv o, double i);              // DeletePropertyOrThrow
int lib_index_key(js_vm* vm, double i, jsv* key);
int lib_create_data(js_vm* vm, jsv o, jsv key, jsv v);         // CreateDataPropertyOrThrow
int lib_ignoring_setter(js_vm* vm, jsv this_val, js_object* home, jsv key, jsv v);  // SetterThatIgnoresPrototypeProperties
jsv lib_array_from_list(js_vm* vm, const jsv* v, uint32_t n);
int lib_list_from_array_like(js_vm* vm, jsv o, jsv* arr);      // a dense array of the elements
int lib_this_number(js_vm* vm, jsv this_val, double* out);
int lib_this_string(js_vm* vm, jsv this_val, jsv* out);        // RequireObjectCoercible + ToString
jsv lib_str(js_vm* vm, const char* s);
bool lib_is_array(jsv v);
int lib_obj_to_string(js_vm* vm, jsv this_val, jsv* out);  // Object.prototype.toString

// the parts
bool js_lib_array_init(js_vm* vm);
int js_lib_array_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
bool js_lib_string_init(js_vm* vm);
int js_lib_string_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
bool js_lib_number_init(js_vm* vm);
int js_lib_number_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
bool js_lib_json_init(js_vm* vm);
int js_json_parse(js_vm* vm, jsv text, jsv* out);
int js_lib_json_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
bool js_lib_regexp_init(js_vm* vm);
int js_lib_regexp_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
bool js_lib_promise_init(js_vm* vm);
int js_lib_promise_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
bool js_lib_map_init(js_vm* vm);
int js_lib_map_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
bool js_lib_typed_init(js_vm* vm);
bool js_lib_typed_host_init(js_vm* vm, js_object* target);  // $262.detachArrayBuffer
int js_lib_typed_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
double js_f16round(double d);  // Math.f16round: through binary16, ties to even
bool js_lib_iter_init(js_vm* vm);
int js_lib_iter_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
bool js_lib_proxy_init(js_vm* vm);
int js_lib_proxy_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
int js_lib_module_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
bool js_lib_dispose_init(js_vm* vm);
int js_lib_dispose_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
bool js_lib_date_init(js_vm* vm);
int js_lib_date_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
// GetSubstitution: captures an array of strings / undefined (or undefined), named an object or undefined
int lib_get_substitution(js_vm* vm, jsv matched, jsv str, uint32_t pos, jsv captures, jsv named, jsv tmpl, jsv* out);

#pragma GCC visibility pop
