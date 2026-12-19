#pragma once
// The JavaScript runtime: values, the garbage-collected heap, objects,
// the bytecode compiler (js_compile.c) and interpreter (js_vm.c), the
// built-ins (js_lib*.c).
//
// Values are NaN-boxed 64-bit words. The heap is the VM's own (js_mem.c):
// size classes in chunks from html_pages_alloc, mark-sweep, non-moving.
// The C stack is scanned conservatively, so native code keeps values in
// ordinary locals; everything on the heap is traced precisely.
//
// Portable C, no libc, no pointer tables in initialized data (ring3
// images carry no relocations): native functions are numbers dispatched
// through one switch (js_native_call).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "js.h"

#pragma GCC visibility push(hidden)

typedef uint64_t jsv;

// ---- values ----
// A double is stored as itself (NaNs canonical: the CPU's default NaN
// 0xFFF8... or 0x7FF8...). Everything else has a top 16 bits >= 0xFFF9.
#define JSV_TAG_SPECIAL 0xFFF9ull
#define JSV_TAG_STR 0xFFFAull
#define JSV_TAG_OBJ 0xFFFBull
#define JSV_TAG_SYM 0xFFFCull
#define JSV_TAG_BIG 0xFFFDull

#define JSV_MK(tag, low) (((uint64_t) (tag) << 48) | (uint64_t) (low))
#define JSV_UNDEF JSV_MK(JSV_TAG_SPECIAL, 0)
#define JSV_NULL JSV_MK(JSV_TAG_SPECIAL, 1)
#define JSV_FALSE JSV_MK(JSV_TAG_SPECIAL, 2)
#define JSV_TRUE JSV_MK(JSV_TAG_SPECIAL, 3)
#define JSV_HOLE JSV_MK(JSV_TAG_SPECIAL, 4)    // an array hole / no value
#define JSV_UNINIT JSV_MK(JSV_TAG_SPECIAL, 5)  // a let/const binding before its declaration (TDZ)
#define JSV_NAN 0x7FF8000000000000ull

#define jsv_tag(v) ((v) >> 48)
#define jsv_is_num(v) (jsv_tag(v) < JSV_TAG_SPECIAL)
#define jsv_is_str(v) (jsv_tag(v) == JSV_TAG_STR)
#define jsv_is_obj(v) (jsv_tag(v) == JSV_TAG_OBJ)
#define jsv_is_sym(v) (jsv_tag(v) == JSV_TAG_SYM)
#define jsv_is_big(v) (jsv_tag(v) == JSV_TAG_BIG)
#define jsv_is_bool(v) ((v) == JSV_TRUE || (v) == JSV_FALSE)
#define jsv_is_nullish(v) ((v) == JSV_UNDEF || (v) == JSV_NULL)
#define jsv_ptr(v) ((void*) (uintptr_t) ((v) & 0xFFFFFFFFFFFFull))
#define jsv_bool(b) ((b) ? JSV_TRUE : JSV_FALSE)

static inline double jsv_num(jsv v) {
    union { uint64_t u; double d; } x = {v};
    return x.d;
}
static inline jsv jsv_from_num(double d) {
    union { double d; uint64_t u; } x = {d};
    return d != d ? JSV_NAN : x.u;
}

// ---- heap cells ----
// Every allocation starts with this header. type 0 is free, 1 a plain
// buffer (owned by some cell), the rest are garbage-collected cells.
typedef struct {
    uint8_t type;
    uint8_t mark;
    uint16_t cls;    // objects: JS_CLASS_*; strings: JS_STR_* flags
    uint32_t aux;    // per type
} js_cell;

enum {
    JS_CELL_FREE,
    JS_CELL_BUF,
    JS_CELL_STRING,
    JS_CELL_SYMBOL,
    JS_CELL_OBJECT,
    JS_CELL_CODE,
    JS_CELL_ENV,
    JS_CELL_SCOPE,  // a compiled scope's names (for dynamic lookup)
    JS_CELL_BIGINT,
};

typedef struct js_vm js_vm;
typedef struct js_object js_object;

// UTF-16 string; an atom is interned (property keys).
#define JS_STR_ATOM 1
#define JS_STR_INDEX 2  // atom whose text is a canonical array index (aux = index)
typedef struct js_string {
    js_cell h;
    uint32_t len;
    uint32_t hash;
    uint16_t u[];
} js_string;

#define JS_SYM_REGISTERED 1
#define JS_SYM_PRIVATE 2  // a class's private name (#x): a key no reflection sees
typedef struct js_symbol {
    js_cell h;  // aux: JS_SYM_REGISTERED (Symbol.for) or JS_SYM_PRIVATE
    jsv desc;   // string or undefined
} js_symbol;

// ---- objects ----
enum {
    JS_CLASS_OBJECT,
    JS_CLASS_ARRAY,
    JS_CLASS_FUNCTION,  // bytecode
    JS_CLASS_NATIVE,    // built-in function
    JS_CLASS_BOUND,
    JS_CLASS_ERROR,
    JS_CLASS_BOOLEAN,
    JS_CLASS_NUMBER,
    JS_CLASS_STRING,
    JS_CLASS_SYMBOL,
    JS_CLASS_ARGUMENTS,  // unmapped
    JS_CLASS_MAPPED_ARGUMENTS,
    JS_CLASS_DATE,
    JS_CLASS_REGEXP,
    JS_CLASS_FOR_IN,     // a for-in iterator's state
    JS_CLASS_ARRAY_ITERATOR,   // js_for_in layout: obj = the target, pos = next index, pad = kind
    JS_CLASS_STRING_ITERATOR,  // js_for_in layout: obj = the string, pos = next index
    JS_CLASS_REGEXP_STRING_ITERATOR,  // js_for_in layout: obj = the matcher, keys = the string, pos = flags
    JS_CLASS_GENERATOR,  // also an async function's suspended frame (no prototype, never exposed)
    JS_CLASS_PROMISE,
    JS_CLASS_ASYNC_FROM_SYNC,  // js_for_in layout: obj = the sync iterator, keys = its next method
    JS_CLASS_MAP, JS_CLASS_SET, JS_CLASS_WEAKMAP, JS_CLASS_WEAKSET,  // js_map
    JS_CLASS_MAP_ITERATOR,  // js_for_in layout: obj = the map (undefined once done), keys = its clear count, pos, pad = kind
    JS_CLASS_ARRAY_BUFFER,
    JS_CLASS_TYPED_ARRAY,   // integer-indexed exotic: elements live in its buffer
    JS_CLASS_DATA_VIEW,     // js_typed_array layout (kind unused)
    JS_CLASS_BIGINT,        // js_wrapper
    JS_CLASS_ITER_HELPER,   // js_iter_helper
    JS_CLASS_ITER_WRAP,     // js_iter_helper: Iterator.from's wrapper
    JS_CLASS_PROXY,         // js_proxy: every internal method goes to js_proxy.c
    JS_CLASS_MODULE,        // js_module (a module record; never seen by scripts)
    JS_CLASS_NAMESPACE,     // js_namespace: a module namespace exotic object
    JS_CLASS_DISPOSABLE,    // js_for_in layout: keys = the resource list, pos = disposed, pad = async
    JS_CLASS_RAW_JSON,      // JSON.rawJSON's result ([[IsRawJSON]]): an ordinary frozen object
    JS_CLASS_REALM,         // js_realm (never seen by scripts)
    JS_CLASS_HOST,          // js_host: an embedder's object (a DOM node's wrapper)
};

// Property attributes.
#define JS_P_WRITABLE 1
#define JS_P_ENUMERABLE 2
#define JS_P_CONFIGURABLE 4
#define JS_P_ACCESSOR 8
#define JS_P_DEFAULT (JS_P_WRITABLE | JS_P_ENUMERABLE | JS_P_CONFIGURABLE)

typedef struct {
    jsv key;    // atom string, symbol, or an index as a number (sparse elements); JSV_HOLE: deleted
    jsv value;  // data value, or the getter (JSV_UNDEF for none)
    jsv set;    // the setter of an accessor
    uint32_t attrs;
    uint32_t pad;
} js_prop;

// Object flags (js_cell.aux).
#define JS_O_EXTENSIBLE 1
#define JS_O_CALLABLE 2
#define JS_O_CONSTRUCTOR 4
#define JS_O_SPARSE 8          // some index keys live in props
#define JS_O_LENGTH_RO 16      // arrays: length is not writable
#define JS_O_CLASS_CTOR 32     // class constructor (not callable without new)
#define JS_O_DERIVED 64

struct js_object {
    js_cell h;
    js_object* proto;
    js_prop* props;    // insertion order, deleted entries have key JSV_HOLE
    uint32_t pcount;   // used entries (incl. deleted)
    uint32_t plive;    // live entries
    uint32_t pcap;
    uint32_t icap;     // hash index size (power of 2), 0 = none (linear search)
    uint32_t* index;   // prop number + 1, 0 empty
    jsv* elems;        // dense elements [0, elen), JSV_HOLE for missing
    uint32_t elen, ecap;
    uint32_t length;   // arrays
    uint32_t pad;
};

typedef struct js_code js_code;
typedef struct js_env js_env;

typedef struct {
    js_object o;
    js_code* code;
    js_env* env;
    jsv this_val;   // arrows: the captured this; also captured new.target
    jsv home;       // methods: the home object (super)
    jsv new_target;
    jsv fields;     // class constructors: an array of element records (kind, key, function) for instances
} js_function;

typedef struct {
    js_object o;
    uint16_t id;     // JS_NF_*
    uint16_t magic;
    uint32_t nslots;
    jsv slots[4];
    js_object* realm;  // [[Realm]]: the js_realm current when it was made
} js_native;

typedef struct {
    js_object o;
    jsv target, this_val;
    uint32_t argc;
    jsv* argv;  // buffer
} js_bound;

typedef struct {
    js_object o;
    jsv value;  // Boolean/Number/String/Symbol wrappers, Date time value
} js_wrapper;

// An embedder's object: ptr and kind are the embedder's, extra is traced
typedef struct {
    js_object o;
    void* ptr;
    uint32_t kind;
    uint32_t pad;
    jsv extra;
} js_host;

typedef struct {
    js_object o;
    js_env* env;      // mapped arguments: the parameters' environment
    uint32_t nmapped; // parameters still mapped (mapped arguments)
    uint32_t pad;
    uint32_t* map;    // buffer: per index the environment slot + 1 it aliases, 0 = not mapped
} js_arguments;

typedef struct {
    js_object o;
    jsv source, flags;   // strings
    void* prog;          // compiled pattern (buffer)
} js_regexp_obj;

typedef struct {
    js_object o;
    jsv obj;        // the object being enumerated (current along the chain)
    jsv keys;       // array of keys
    uint32_t pos;
    uint32_t pad;
    jsv visited;    // object used as a set of keys seen
} js_for_in;

// ---- compiled code ----
typedef struct js_scope_names {
    js_cell h;           // aux: count
    jsv names[];         // atoms (slot i of the environment), then count flags (numbers: 1 const, 2 callee)
} js_scope_names;

// Exception handler ranges.
typedef struct {
    uint32_t start, end, handler;
    uint16_t stack;    // operand stack depth at the handler
    uint16_t env;      // environment nesting depth at the handler
} js_handler;

#define JS_CODE_STRICT 1
#define JS_CODE_ARROW 2
#define JS_CODE_CTOR 4        // has [[Construct]]
#define JS_CODE_USES_THIS 8
#define JS_CODE_ARGS 16       // needs an arguments object
#define JS_CODE_MAPPED 32     // ... mapped
#define JS_CODE_SIMPLE 64     // simple parameter list
#define JS_CODE_METHOD 128
#define JS_CODE_CLASS 256     // class constructor
#define JS_CODE_DERIVED 512
#define JS_CODE_PARAM_ENV 1024 // parameters live in the function environment
#define JS_CODE_EVAL 2048     // eval code
#define JS_CODE_GLOBAL 4096   // script code
#define JS_CODE_GENERATOR 8192
#define JS_CODE_ASYNC 16384
#define JS_CODE_EVAL_PARAMS 32768  // eval code called from parameter expressions
#define JS_CODE_EVAL_ARGS 65536    // ... of a function with an arguments object (not an arrow)
#define JS_CODE_NEW_TARGET 131072  // new.target is allowed here: a function, or an arrow inside one
#define JS_CODE_NAME_FIELD 524288  // a field initializer that is an anonymous function: named after the field
#define JS_CODE_FIELD_INIT 262144  // a class field initializer, or an arrow inside one (eval: no `arguments`)

struct js_code {
    js_cell h;
    uint32_t flags;
    uint16_t nparams;     // formal parameter count before a default/rest (function.length)
    uint16_t nargs;       // parameter slots
    uint32_t nlocals;     // frame locals (parameters first)
    uint32_t maxstack;
    uint32_t bclen, nconsts, nhandlers;
    uint8_t* bc;          // buffer
    jsv* consts;          // buffer
    js_handler* handlers; // buffer
    uint32_t* lines;      // buffer: pairs (pc, source position)
    uint32_t nlines;
    uint32_t fenv_size;   // slots of the function environment (0: none)
    js_scope_names* fenv_names;
    jsv name;             // string
    jsv source;           // the whole source string (Function.prototype.toString)
    uint32_t src_start, src_end;
    uint32_t arguments_slot;  // local or env slot of `arguments` (+1, 0 none)
    uint32_t pad;
    js_object* realm;     // the js_realm it was compiled in: its closures' [[Realm]]
};

// A heap environment: captured bindings, block scopes, with objects.
#define JS_ENV_DECL 0
#define JS_ENV_WITH 1
#define JS_ENV_GLOBAL 2  // the global lexical environment (slots: names grow)
#define JS_ENV_FUNC 3    // a function's (or strict eval's) variable environment: eval adds vars to obj
struct js_env {
    js_cell h;           // cls: JS_ENV_*; aux: slot count
    js_env* parent;
    js_scope_names* names;  // NULL when never looked up by name
    jsv obj;             // with: the object
    jsv slots[];
};

// ---- the VM ----
typedef struct {
    js_code* code;
    js_function* func;   // NULL for script/eval code
    uint32_t pc;
    uint32_t base;       // index in vm->stack of local 0
    uint32_t sp_base;    // operand stack start
    uint32_t argc;       // actual argument count
    uint32_t args;       // index of the actual arguments (copied)
    js_env* env;
    jsv this_val;
    jsv new_target;
    uint32_t env_depth;  // PUSH_ENV depth (handlers restore it)
    uint32_t nhandler_base;
    uint32_t ret_sp;     // vm->sp after the frame returns (the result is pushed there unless native_boundary)
    bool construct;
    bool native_boundary;  // return to native code after this frame
    js_object* gen;      // a generator's frame: its generator object
    js_object* caller_realm;  // the realm to go back to when the frame is popped
} js_frame;

typedef struct {
    uint32_t pc;         // the handler
    uint32_t sp;         // operand stack height at OP_TRY
    uint32_t frame;      // index of the frame it belongs to
    uint32_t pad;
    js_env* env;         // the environment at OP_TRY
} js_try;

// A generator: while suspended, its frame's stack region (arguments,
// locals, operands) and try records live here, positions relative to the
// region's start; resuming copies them back on top of the stack.
enum { JS_GEN_START, JS_GEN_YIELD, JS_GEN_RUNNING, JS_GEN_DONE, JS_GEN_AWAIT_RETURN };
typedef struct {
    js_object o;
    uint32_t state;      // JS_GEN_*
    bool raw;            // the last yield was a yield*'s: next() returns the inner result as it is
    bool async_fn;       // an async function's frame: its result promise
    bool async_gen;      // an async generator: requests (mode, value, promise) queue up
    jsv promise;
    jsv queue;
    uint32_t nstack, stack_cap, ntries;
    js_frame frame;
    jsv* stack;          // buffer
    js_try* tries;       // buffer
} js_generator;
int js_gen_resume(js_vm* vm, jsv gen, int mode, jsv v, jsv* out);  // mode 0 next, 1 throw, 2 return
int js_async_resume(js_vm* vm, jsv gen, int mode, jsv v);           // after an await: 0 fulfilled, 1 rejected
int js_async_gen_request(js_vm* vm, jsv gen, int mode, jsv v, jsv* out);  // next / throw / return: a promise
int js_async_gen_return_settled(js_vm* vm, jsv gen, bool reject, jsv v);  // a completed one's awaited return value
jsv js_iter_result(js_vm* vm, jsv v, bool done);                     // CreateIterResultObject (undefined: out of memory)

// ---- explicit resource management (js_lib_dispose.c) ----
// A resource list: an array [needsAwait, hasAwaited, (value, method, kind)...]; kind 0 a sync
// disposal, 1 async, 2 async from a sync method.
jsv js_dispose_list(js_vm* vm);                                    // a new one (undefined: out of memory)
int js_dispose_add(js_vm* vm, jsv list, jsv v, int hint);          // AddDisposableResource: hint 0 using, 1 await using
void js_dispose_combine(js_vm* vm, jsv* err, jsv e);               // err: JSV_HOLE or the error so far
// one step of DisposeResources: 1 an awaitable pushed to *aw, 0 done (errors combined into *err)
int js_dispose_step(js_vm* vm, jsv list, jsv* err, jsv* aw);
jsv js_suppressed_error(js_vm* vm, jsv error, jsv suppressed);

// ---- modules (js_module.c) ----
typedef struct {
    js_object o;
    jsv url;
    js_code* init;           // runs at link time in env: function declarations, TDZ marks
    js_code* body;           // the evaluation (an async function with top-level await)
    jsv desc;                // the static part (js_compile_module)
    js_env* env;
    jsv requested;           // the requested modules, in desc's order
    jsv imports;             // per import slot: (module, environment slot) - slot -1: a namespace value, -2: JSON
    jsv ns, meta, error, cap, async_parents, cycle_root, json;  // json: a synthetic module's default export
    uint32_t status, dfs_index, dfs_anc, pending;
    double async_order;      // [[AsyncEvaluationOrder]], 0 when not async
    bool has_tla, has_error, synthetic;
} js_module;
typedef struct {
    js_object o;
    jsv module, names;       // names: the export names, sorted
} js_namespace;
js_env* js_env_new(js_vm* vm, uint32_t kind, uint32_t size, js_scope_names* names, js_env* parent);
int js_run_module_code(js_vm* vm, js_code* code, js_env* env, jsv* out);
int js_module_run(js_vm* vm, jsv referrer, jsv spec, jsv* out);   // load, link, evaluate: *out its promise
int js_module_run_source(js_vm* vm, jsv url, jsv key, jsv bytes, jsv* out);  // an inline module (key: its registry key)
int js_import_call(js_vm* vm, js_env* env, uint32_t hops, jsv spec, jsv opts, jsv* out);
int js_import_meta(js_vm* vm, js_env* env, uint32_t hops, jsv* out);
int js_get_import(js_vm* vm, js_env* env, uint32_t hops, uint32_t idx, jsv name, jsv* out);
// namespace objects (2: a symbol key, the ordinary method applies)
int js_ns_has(js_vm* vm, js_object* o, jsv key);
int js_ns_get(js_vm* vm, js_object* o, jsv key, jsv* out);
int js_ns_delete(js_vm* vm, js_object* o, jsv key, bool strict);
int js_ns_own_keys(js_vm* vm, js_object* o, jsv arr);

// ---- Proxy (js_proxy.c) ----
typedef struct {
    js_object o;
    jsv target, handler;     // both null once revoked
} js_proxy;
int js_proxy_get_proto(js_vm* vm, js_object* o, js_object** out);
int js_proxy_set_proto(js_vm* vm, js_object* o, js_object* p);
int js_proxy_is_extensible(js_vm* vm, js_object* o);
int js_proxy_prevent_extensions(js_vm* vm, js_object* o);
int js_proxy_has(js_vm* vm, js_object* o, jsv key);
int js_proxy_get(js_vm* vm, js_object* o, jsv key, jsv receiver, jsv* out);
int js_proxy_set(js_vm* vm, js_object* o, jsv key, jsv v, jsv receiver, bool strict);
int js_proxy_delete(js_vm* vm, js_object* o, jsv key, bool strict);
int js_proxy_own_keys(js_vm* vm, js_object* o, jsv* out);
int js_proxy_call(js_vm* vm, js_object* o, jsv this_val, uint32_t argc, const jsv* argv, jsv* out);
int js_proxy_construct(js_vm* vm, js_object* o, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);

// ---- iterator helpers (js_lib_iter.c) ----
typedef struct {
    js_object o;
    jsv iter, next;          // the underlying iterator record
    jsv fn;                  // mapper / predicate (Iterator.concat: its (iterable, method) list)
    jsv inner, inner_next;   // flatMap / concat: the current inner iterator
    double counter, limit;
    uint8_t kind, state;
} js_iter_helper;

// ---- BigInt (js_bigint.c) ----
typedef struct {
    js_cell h;
    uint32_t n;          // limbs
    uint32_t neg;
    uint32_t d[];        // magnitude, least significant limb first, no leading zero limbs
} js_bigint;
enum { JS_BIG_ADD, JS_BIG_SUB, JS_BIG_MUL, JS_BIG_DIV, JS_BIG_MOD, JS_BIG_EXP, JS_BIG_SHL, JS_BIG_SAR, JS_BIG_SHR,
       JS_BIG_AND, JS_BIG_OR, JS_BIG_XOR, JS_BIG_NEG, JS_BIG_NOT, JS_BIG_INC, JS_BIG_DEC };
jsv js_big_from_u64(js_vm* vm, uint64_t v, bool neg);   // undefined: an exception is pending
jsv js_big_from_i64(js_vm* vm, int64_t v);
jsv js_big_from_double(js_vm* vm, double d);          // d integral
jsv js_big_literal(js_vm* vm, const uint8_t* s, uint32_t len);
int js_big_from_string(js_vm* vm, jsv str, jsv* out); // StringToBigInt: 1, 0 not one, -1 exception
jsv js_big_to_string(js_vm* vm, jsv x, int radix);
double js_big_to_double(jsv x);
uint64_t js_big_to_u64(jsv x);                        // two's complement low 64 bits
bool js_big_is_zero(jsv x);
bool js_big_eq(jsv a, jsv b);
int js_big_cmp(jsv a, jsv b);
int js_big_cmp_num(js_vm* vm, jsv a, double d);       // 2 for NaN
uint32_t js_big_hash(jsv x);
int js_big_binop(js_vm* vm, int op, jsv a, jsv b, jsv* out);
int js_big_unop(js_vm* vm, int op, jsv a, jsv* out);
int js_big_as_n(js_vm* vm, uint64_t bits, jsv x, bool is_signed, jsv* out);
int js_to_bigint(js_vm* vm, jsv v, jsv* out);         // ToBigInt

// ---- Map / Set / WeakMap / WeakSet (js_lib_map.c) ----
typedef struct {
    js_object o;
    jsv* keys;           // buffer: entries in insertion order, JSV_HOLE for a deleted one
    jsv* vals;           // buffer (maps only)
    uint32_t len, cap;   // entries used / allocated
    uint32_t size;       // live entries
    uint32_t icap;       // index slots (a power of 2)
    uint32_t* index;     // buffer: entry + 1, 0 empty
    uint32_t clears;     // clear() count: iterators from before it start over
    uint32_t niters;     // live iterators: no compaction while any runs
    bool kind_map;
} js_map;

// ---- ArrayBuffer, typed arrays, DataView (js_lib_typed.c) ----
enum { JS_TA_INT8, JS_TA_UINT8, JS_TA_UINT8C, JS_TA_INT16, JS_TA_UINT16, JS_TA_INT32, JS_TA_UINT32,
       JS_TA_FLOAT16, JS_TA_FLOAT32, JS_TA_FLOAT64, JS_TA_BIGINT64, JS_TA_BIGUINT64, JS_TA_COUNT };
typedef struct {
    js_object o;
    uint8_t* data;          // buffer (max_len bytes for a resizable one)
    uint64_t len, max_len;
    bool detached, resizable;
    bool immutable;         // transferToImmutable / sliceToImmutable: never written, resized or detached
} js_array_buffer;
// an ArrayBuffer holding a copy of data / a Uint8Array over all of buffer; undefined: an exception
jsv js_array_buffer_from(js_vm* vm, const uint8_t* data, uint64_t len);
jsv js_uint8_array_of(js_vm* vm, jsv buffer);
typedef struct {
    js_object o;
    jsv buffer;             // the ArrayBuffer
    uint64_t offset;        // in bytes
    uint64_t length;        // elements (typed arrays) / bytes (DataView); unused when tracking
    uint32_t kind;          // JS_TA_*
    bool tracking;          // length follows a resizable buffer
} js_typed_array;
// integer-indexed exotic objects: hooks for js_obj.c
bool js_ta_numeric_key(js_vm* vm, jsv key, double* idx);   // CanonicalNumericIndexString
bool js_ta_valid(js_object* ta, double idx);                // IsValidIntegerIndex
jsv js_ta_get(js_vm* vm, js_object* ta, uint64_t i);     // undefined only when out of memory
int js_ta_set(js_vm* vm, js_object* ta, double idx, jsv v);  // TypedArraySetElement
uint64_t js_ta_length(js_object* ta);                       // 0 when out of bounds
bool js_ta_fixed(js_object* ta);                            // IsTypedArrayFixedLength
bool js_ta_immutable(js_object* o);       // its buffer is immutable: elements read-only
bool js_ta_length_oob(js_object* ta);                       // IsTypedArrayOutOfBounds

// ---- promises (js_lib_promise.c) ----
enum { JS_PROMISE_PENDING, JS_PROMISE_FULFILLED, JS_PROMISE_REJECTED };
typedef struct {
    js_object o;
    uint32_t state;      // JS_PROMISE_*
    bool handled;
    jsv result;
    jsv reactions;       // array of (capability promise, resolve, reject, on fulfilled, on rejected), pending only
} js_promise;
jsv js_promise_new(js_vm* vm);                                  // a pending %Promise%, or undefined (out of memory)
int js_promise_settle(js_vm* vm, jsv p, bool reject, jsv v);    // resolve (thenables followed) or reject
int js_promise_await(js_vm* vm, jsv v, jsv gen);                // PromiseResolve + then resuming gen
int js_promise_react(js_vm* vm, jsv v, jsv on_ok, jsv on_err);  // PromiseResolve(%Promise%, v) + PerformPromiseThen
int js_enqueue_call(js_vm* vm, jsv f, jsv arg);              // a job calling f(arg)
int js_run_jobs(js_vm* vm);                                     // drains the job queue; -1: an uncatchable stop
int js_async_from_sync(js_vm* vm, jsv iter, jsv next, jsv* out_iter, jsv* out_next);  // CreateAsyncFromSyncIterator

// Chunked heap (js_mem.c).
typedef struct js_chunk js_chunk;

#define JS_MAX_FRAMES 4096
#define JS_STACK_SLOTS (1u << 18)
#define JS_MAX_NATIVE_DEPTH 256

struct js_vm {
    // heap
    js_chunk** chunks;      // sorted by address
    uint32_t nchunks, chunk_cap;
    void* free_lists[64];
    uint64_t heap_bytes;    // in chunks
    uint64_t allocated;     // since the last collection
    uint64_t live_after_gc;
    uint64_t gc_threshold;
    uint32_t gc_count;
    bool gc_running;
    uint32_t no_gc;         // > 0: collections are postponed (the compiler holds values off the roots)
    bool out_of_memory;
    uintptr_t stack_top;    // C stack: scanned from here down
    void* mark_stack;       // buffer
    uint32_t mark_len, mark_cap;
    bool mark_overflow;
    // atoms (weak)
    js_string** atoms;
    uint32_t atom_cap, atom_count, atom_used;  // used: live + tombstones
    // interpreter
    jsv* stack;             // JS_STACK_SLOTS
    uint32_t sp;
    js_frame* frames;
    uint32_t nframes;
    js_try* tries;
    uint32_t ntries, try_cap;
    uint32_t native_depth;
    jsv exc;                // the pending exception
    bool has_exc;
    // the current realm: realm is its js_realm; the fields below are copies of
    // its record (js_realm_enter), read directly everywhere. A realm's fields
    // never change once it is set up.
    js_object* realm;
    js_object* global;
    js_env* global_env;     // let/const/class of scripts
    js_object* proto[64];   // JS_PROTO_*
    js_object* ctor[64];
    jsv sym[16];            // well-known symbols
    jsv atom_cache[256];    // common atoms (JS_ATOM_*)
    jsv eval_fn;
    jsv throw_type_error;
    js_object* symbol_registry;
    // output (print)
    void (*print)(void* ctx, const char* s, uint32_t len);
    void* print_ctx;
    // wall clock in ms since the epoch (UTC); NULL reads as 0
    double (*now)(void* ctx);
    void* now_ctx;
    // modules: the host resolves a specifier against its referrer's URL and
    // fetches a URL's bytes as an ArrayBuffer (js_array_buffer_from)
    int (*module_resolve)(js_vm* vm, void* ctx, jsv referrer, jsv specifier, jsv* url);
    int (*module_fetch)(js_vm* vm, void* ctx, jsv url, jsv* bytes);
    void* module_ctx;
    jsv modules;            // the registry: URL (JavaScript) or "<type> URL" -> module record
    jsv script_url;         // the referrer of import() in scripts
    bool import_meta_url;   // import.meta gets url (the module's URL), as in a browser
    double async_order;     // the last [[AsyncEvaluationOrder]]
    jsv jobs;               // the job queue: (kind, a, b, c, d) records from job_head on
    uint32_t job_head;
    uint64_t steps;         // instructions executed
    uint64_t step_limit;    // 0 = none; reaching it throws (an uncatchable stop)
    // the embedder: natives with ids from NF_HOST go to host_call; host_roots
    // is kept alive by the collector
    int (*host_call)(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
    void* host_ctx;
    jsv host_roots;
    bool interrupted;
};

enum {
    JS_PROTO_OBJECT, JS_PROTO_FUNCTION, JS_PROTO_ARRAY, JS_PROTO_ERROR, JS_PROTO_BOOLEAN,
    JS_PROTO_NUMBER, JS_PROTO_STRING, JS_PROTO_SYMBOL, JS_PROTO_DATE, JS_PROTO_REGEXP,
    JS_PROTO_EVAL_ERROR, JS_PROTO_RANGE_ERROR, JS_PROTO_REFERENCE_ERROR, JS_PROTO_SYNTAX_ERROR,
    JS_PROTO_TYPE_ERROR, JS_PROTO_URI_ERROR, JS_PROTO_ITERATOR, JS_PROTO_ARRAY_ITERATOR,
    JS_PROTO_GENERATOR,           // %GeneratorPrototype%
    JS_PROTO_GENERATOR_FUNCTION,  // %GeneratorFunction.prototype%
    JS_PROTO_PROMISE,
    JS_PROTO_AGGREGATE_ERROR,
    JS_PROTO_ASYNC_FUNCTION,      // %AsyncFunction.prototype%
    JS_PROTO_ASYNC_ITERATOR,      // %AsyncIteratorPrototype%
    JS_PROTO_ASYNC_GENERATOR,     // %AsyncGeneratorPrototype%
    JS_PROTO_ASYNC_GENERATOR_FUNCTION,
    JS_PROTO_ASYNC_FROM_SYNC,     // %AsyncFromSyncIteratorPrototype%
    JS_PROTO_MAP, JS_PROTO_SET, JS_PROTO_WEAKMAP, JS_PROTO_WEAKSET, JS_PROTO_MAP_ITERATOR, JS_PROTO_SET_ITERATOR,
    JS_PROTO_ARRAY_BUFFER, JS_PROTO_DATA_VIEW, JS_PROTO_TYPED_ARRAY,  // %TypedArray.prototype%
    JS_PROTO_BIGINT,
    JS_PROTO_ITER_HELPER, JS_PROTO_ITER_WRAP,
    JS_PROTO_SUPPRESSED_ERROR, JS_PROTO_DISPOSABLE_STACK, JS_PROTO_ASYNC_DISPOSABLE_STACK,
    JS_PROTO_TA_FIRST,      // Int8Array.prototype .. (JS_TA_COUNT of them)
    JS_PROTO_COUNT
};
enum { JS_ERR_ERROR, JS_ERR_EVAL, JS_ERR_RANGE, JS_ERR_REFERENCE, JS_ERR_SYNTAX, JS_ERR_TYPE, JS_ERR_URI };
enum { JS_SYM_ITERATOR, JS_SYM_HAS_INSTANCE, JS_SYM_TO_PRIMITIVE, JS_SYM_TO_STRING_TAG,
       JS_SYM_UNSCOPABLES, JS_SYM_SPECIES, JS_SYM_IS_CONCAT_SPREADABLE, JS_SYM_ASYNC_ITERATOR,
       JS_SYM_MATCH, JS_SYM_MATCH_ALL, JS_SYM_REPLACE, JS_SYM_SEARCH, JS_SYM_SPLIT, JS_SYM_DISPOSE,
       JS_SYM_ASYNC_DISPOSE, JS_SYM_COUNT };

// ---- js_mem.c ----
bool js_mem_init(js_vm* vm);
void js_mem_free(js_vm* vm);
void* js_cell_alloc(js_vm* vm, uint32_t type, uint64_t size);  // zeroed; NULL + out_of_memory
void* js_buf_alloc(js_vm* vm, uint64_t size);                  // zeroed
void* js_buf_realloc(js_vm* vm, void* p, uint64_t size);       // keeps the contents
void js_buf_free(js_vm* vm, void* p);
void js_gc(js_vm* vm);
void js_gc_maybe(js_vm* vm);   // collects when enough was allocated

// ---- js_str.c ----
js_string* js_str_new(js_vm* vm, uint32_t len);          // uninitialized text
jsv js_str_from_utf8(js_vm* vm, const char* s, uint32_t len);
jsv js_str_from_ascii(js_vm* vm, const char* s);
jsv js_str_from_u16(js_vm* vm, const uint16_t* u, uint32_t len);
jsv js_str_concat(js_vm* vm, jsv a, jsv b);
jsv js_str_sub(js_vm* vm, jsv s, uint32_t start, uint32_t end);
bool js_str_eq(jsv a, jsv b);
int js_str_cmp(jsv a, jsv b);  // code unit order
uint32_t js_str_hash(const uint16_t* u, uint32_t len);
jsv js_intern(js_vm* vm, jsv s);                          // the interned string
jsv js_intern_ascii(js_vm* vm, const char* s);
jsv js_intern_u16(js_vm* vm, const uint16_t* u, uint32_t len);
void js_intern_sweep(js_vm* vm);
bool js_str_is_index(const uint16_t* u, uint32_t len, uint32_t* out);  // canonical array index
// number <-> string (js_num.c)
jsv js_num_to_str(js_vm* vm, double d);
jsv js_num_to_str_radix(js_vm* vm, double d, int radix);
uint32_t js_dtoa(double d, char* out);   // shortest round trip, ECMAScript Number::toString; returns length
double js_str_to_num(const uint16_t* u, uint32_t len);   // StringToNumber
double js_parse_decimal(const char* digits, uint32_t ndigits, int32_t exp10);  // digits * 10^exp10 correctly rounded
double js_lit_number(const uint8_t* s, uint32_t len);    // a numeric literal's value
uint32_t js_fmt_fixed(double d, int digits, char* out);
uint32_t js_fmt_exp(double d, int digits, char* out);    // digits < 0: as many as needed
uint32_t js_fmt_precision(double d, int p, char* out);
// UTF-8 for output
uint32_t js_str_to_utf8(jsv s, char* out, uint32_t cap);  // lone surrogates as U+FFFD
uint32_t js_str_to_wtf8(jsv s, char* out, uint32_t cap);  // lone surrogates as their 3-byte form (source for eval)

// ---- js_obj.c ----
js_object* js_obj_new(js_vm* vm, js_object* proto, uint32_t cls, uint64_t size);
jsv js_obj_plain(js_vm* vm);
jsv js_array_new(js_vm* vm, uint32_t len);
// keys: atoms, symbols, or index numbers (js_to_key)
bool js_key_index(jsv key, uint32_t* idx);
js_prop* js_own_prop(js_object* o, jsv key);       // props only (not dense elements)
// Property descriptor for [[GetOwnProperty]] / [[DefineOwnProperty]].
typedef struct {
    jsv value, get, set;
    uint32_t attrs;     // JS_P_*
    uint32_t has;       // which fields are present: JS_D_*
} js_desc;
#define JS_D_VALUE 1
#define JS_D_WRITABLE 2
#define JS_D_GET 4
#define JS_D_SET 8
#define JS_D_ENUMERABLE 16
#define JS_D_CONFIGURABLE 32
int js_get_own(js_vm* vm, js_object* o, jsv key, js_desc* d);        // 1 found, 0 not, -1 exception
int js_define(js_vm* vm, js_object* o, jsv key, const js_desc* d, bool throw);  // 1 ok, 0 rejected, -1 exc
bool js_define_value(js_vm* vm, js_object* o, jsv key, jsv v, uint32_t attrs);  // plain define, no checks
bool js_define_accessor(js_vm* vm, js_object* o, jsv key, jsv get, jsv set, uint32_t attrs);
int js_get(js_vm* vm, jsv obj, jsv key, jsv receiver, jsv* out);    // 0 ok, -1 exc
int js_set(js_vm* vm, jsv obj, jsv key, jsv v, jsv receiver, bool strict);  // 1 ok, 0 failed (sloppy), -1 exc
int js_has(js_vm* vm, js_object* o, jsv key);                       // 1/0/-1
int js_delete(js_vm* vm, js_object* o, jsv key, bool strict);       // 1 deleted, 0 not, -1 exc
int js_own_keys(js_vm* vm, js_object* o, jsv* out_array, uint32_t which);  // array of keys
#define JS_KEYS_STRINGS 1
#define JS_KEYS_SYMBOLS 2
#define JS_KEYS_ENUM_ONLY 4
int js_set_length(js_vm* vm, js_object* a, jsv len, bool strict);
bool js_array_push(js_vm* vm, js_object* a, jsv v);   // dense append, no checks
int js_prevent_extensions(js_vm* vm, js_object* o);     // 1 / 0 / -1
int js_is_extensible(js_vm* vm, js_object* o);         // 1 / 0 / -1
int js_get_proto(js_vm* vm, js_object* o, js_object** out);  // [[GetPrototypeOf]]: 0 / -1
int js_set_proto(js_vm* vm, js_object* o, js_object* p);     // [[SetPrototypeOf]]: 1 / 0 / -1
int js_is_array(js_vm* vm, jsv v);                     // IsArray (through proxies): 1 / 0 / -1
int js_to_desc(js_vm* vm, jsv o, js_desc* d);          // ToPropertyDescriptor
int js_ns_get_own(js_vm* vm, js_object* o, jsv key, js_desc* d);
int js_ns_define(js_vm* vm, js_object* o, jsv key, const js_desc* d, bool throw);
int js_proxy_get_own(js_vm* vm, js_object* o, jsv key, js_desc* d);
int js_proxy_define(js_vm* vm, js_object* o, jsv key, const js_desc* d, bool throw);
int js_from_desc_partial(js_vm* vm, const js_desc* d, jsv* out);  // FromPropertyDescriptor (only its fields)
jsv js_get_simple(js_vm* vm, jsv obj, jsv key);       // no exceptions expected: returns undefined on any

// ---- js_vm.c / conversions ----
bool js_vm_init(js_vm* vm);
// Realms: js_realm_new sets up a new realm's intrinsics and global object
// (the current realm stays); js_realm_enter makes one current. Calling a
// function switches to its [[Realm]] and back.
typedef struct {
    js_object o;
    js_object* global;
    js_env* global_env;
    js_object* proto[64];
    js_object* ctor[64];
    jsv eval_fn, throw_type_error;
} js_realm;
js_object* js_realm_new(js_vm* vm);
void js_realm_enter(js_vm* vm, js_object* realm);
int js_function_realm(js_vm* vm, jsv f, js_object** out);  // GetFunctionRealm
void js_vm_free(js_vm* vm);
int js_throw(js_vm* vm, jsv v);                          // returns -1
int js_throw_error(js_vm* vm, int kind, const char* msg);  // returns -1
int js_throw_error_v(js_vm* vm, int kind, const char* msg, jsv name);
jsv js_make_error(js_vm* vm, int kind, jsv msg);
int js_to_primitive(js_vm* vm, jsv v, int hint, jsv* out);  // hint 0 default, 1 number, 2 string
int js_ordinary_to_primitive(js_vm* vm, jsv o, bool string_first, jsv* out);
int js_to_number(js_vm* vm, jsv v, double* out);
int js_to_numeric(js_vm* vm, jsv v, jsv* out);
int js_to_string(js_vm* vm, jsv v, jsv* out);
int js_to_object(js_vm* vm, jsv v, jsv* out);
int js_to_key(js_vm* vm, jsv v, jsv* out);
int js_to_int32(js_vm* vm, jsv v, int32_t* out);
int js_to_uint32(js_vm* vm, jsv v, uint32_t* out);
int js_to_integer(js_vm* vm, jsv v, double* out);        // ToIntegerOrInfinity
int js_to_length(js_vm* vm, jsv v, double* out);
bool js_to_bool(jsv v);
jsv js_typeof(js_vm* vm, jsv v);
bool js_strict_eq(jsv a, jsv b);
bool js_same_value(jsv a, jsv b);
bool js_same_value_zero(jsv a, jsv b);
int js_loose_eq(js_vm* vm, jsv a, jsv b);                // 1/0/-1
bool js_is_callable(jsv v);
bool js_is_constructor(jsv v);
int js_call(js_vm* vm, jsv f, jsv this_val, uint32_t argc, const jsv* argv, jsv* out);
int js_construct(js_vm* vm, jsv f, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
int js_instance_of(js_vm* vm, jsv v, jsv target);        // 1/0/-1
int js_ordinary_has_instance(js_vm* vm, jsv c, jsv v);
int js_set_integrity(js_vm* vm, js_object* o, bool frozen);   // SetIntegrityLevel (sealed / frozen)
// iteration (GetIterator / IteratorStep / IteratorClose)
int js_get_iterator(js_vm* vm, jsv v, jsv* iter, jsv* next);
int js_iter_step(js_vm* vm, jsv iter, jsv next, jsv* value, bool* done);
int js_iter_close(js_vm* vm, jsv iter, bool throwing);   // throwing: keeps the pending exception, ignores errors
int js_copy_data(js_vm* vm, js_object* target, jsv src, js_object* excluded);  // CopyDataProperties
jsv js_function_new(js_vm* vm, js_code* code, js_env* env);
jsv js_native_new(js_vm* vm, uint32_t id, uint32_t magic, const char* name, uint32_t length);
int js_get_prototype_from_ctor(js_vm* vm, jsv ctor, int def, js_object** out);
// run a script / eval
typedef struct {
    bool ok;
    jsv value;        // completion value, or the exception
} js_result;
js_result js_eval_script(js_vm* vm, const uint8_t* src, uint32_t len, bool strict);
// in_params: called from parameter expressions (their bindings are a separate environment)
int js_direct_eval(js_vm* vm, jsv src, bool strict, js_env* env, jsv this_val, js_function* fn, jsv new_target,
                   int in_params, jsv* out);
jsv js_error_to_string_simple(js_vm* vm, jsv exc);   // for reports

// ---- js_math.c ----
double js_fmod(double a, double b);    // ECMAScript %: exact
double js_pow(double a, double b);     // Number::exponentiate
double js_floor(double d);
double js_ceil(double d);
double js_trunc(double d);
double js_sqrt(double d);
double js_exp(double d);
double js_log(double d);
double js_sin(double d);
double js_cos(double d);
double js_tan(double d);
double js_atan(double d);
double js_atan2(double y, double x);
double js_asin(double d);
double js_acos(double d);

// ---- js_compile.c ----
// Compiles a parsed program. Errors (early errors the parser doesn't
// check, or limits) come back as a message.
typedef struct {
    js_env* env;            // eval: the caller's environment (NULL: global)
    js_scope_names** chain; // eval: names visible
    bool eval;
    bool strict_caller;
    bool in_function;       // eval inside a function (new.target, super ...)
    bool in_method;
    bool in_derived_ctor;
    uint8_t in_params;      // eval called from parameter expressions: 1, 2 when the function has an arguments object
} js_compile_opts;
js_code* js_compile_module(js_vm* vm, const js_program* prog, const uint8_t* src, uint32_t len, jsv source,
                           js_code** body_out, jsv* desc_out, const char** err);
js_code* js_compile(js_vm* vm, const js_program* prog, const uint8_t* src, uint32_t len, jsv source,
                    const js_compile_opts* opts, const char** err);

// ---- js_lib.c ----
bool js_lib_init(js_vm* vm);
int js_native_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);
int js_regexp_new(js_vm* vm, jsv pattern, jsv flags, jsv* out);
// js_re.c: the compiler and matcher. A program is a js_buf of words.
enum { JS_RE_G = 1, JS_RE_I = 2, JS_RE_M = 4, JS_RE_S = 8, JS_RE_U = 16, JS_RE_Y = 32, JS_RE_D = 64, JS_RE_V = 128 };
int js_re_flags(const uint16_t* f, uint32_t n);
uint32_t* js_re_compile(js_vm* vm, const uint16_t* pat, uint32_t len, int flags, const char** err);  // a checked pattern
uint32_t js_re_ncaps(const uint32_t* prog);  // groups + 1
bool js_re_has_names(const uint32_t* prog);
const uint32_t* js_re_group_name(const uint32_t* prog, uint32_t g, uint32_t* len);  // code points, or NULL
// Matches from start on (only at start when sticky): 1 with caps (2 per group,
// -1 unset) filled, 0 when none, -1 with an exception (too complex, memory).
int js_re_exec(js_vm* vm, const uint32_t* prog, const uint16_t* s, uint32_t len, uint32_t start, bool sticky,
               int32_t* caps);   // a RegExp object (literals)
bool js_lib_host_init(js_vm* vm, js_object* target);              // gc() and evalScript() for test hosts ($262)

// Atoms used by the runtime (vm->atom_cache).
enum {
    JS_ATOM_EMPTY, JS_ATOM_LENGTH, JS_ATOM_PROTOTYPE, JS_ATOM_CONSTRUCTOR, JS_ATOM_NAME, JS_ATOM_MESSAGE,
    JS_ATOM_TO_STRING, JS_ATOM_VALUE_OF, JS_ATOM_UNDEFINED, JS_ATOM_NULL, JS_ATOM_TRUE, JS_ATOM_FALSE,
    JS_ATOM_NUMBER, JS_ATOM_STRING, JS_ATOM_BOOLEAN, JS_ATOM_OBJECT, JS_ATOM_FUNCTION, JS_ATOM_SYMBOL,
    JS_ATOM_BIGINT, JS_ATOM_CALLEE, JS_ATOM_CALLER, JS_ATOM_ARGUMENTS, JS_ATOM_GET, JS_ATOM_SET,
    JS_ATOM_VALUE, JS_ATOM_WRITABLE, JS_ATOM_ENUMERABLE, JS_ATOM_CONFIGURABLE, JS_ATOM_EVAL,
    JS_ATOM_NAN, JS_ATOM_INFINITY, JS_ATOM_NEG_INFINITY, JS_ATOM_ZERO, JS_ATOM_INDEX, JS_ATOM_INPUT,
    JS_ATOM_LAST_INDEX, JS_ATOM_SOURCE, JS_ATOM_FLAGS, JS_ATOM_GLOBAL, JS_ATOM_STACK, JS_ATOM_JOIN,
    JS_ATOM_TO_JSON, JS_ATOM_DONE, JS_ATOM_NEXT, JS_ATOM_CAUSE, JS_ATOM_TO_ISO_STRING, JS_ATOM_GROUPS, JS_ATOM_RETURN, JS_ATOM_THROW,
    JS_ATOM_COUNT
};
#define JS_A(vm, id) ((vm)->atom_cache[id])

#pragma GCC visibility pop
