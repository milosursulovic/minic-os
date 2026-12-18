// ArrayBuffer (resizable too), the typed arrays and DataView (ECMAScript
// 25.1, 23.2, 25.3). A typed array is an integer-indexed exotic object:
// js_obj.c sends every canonical numeric key to the js_ta_* hooks here, so
// its elements live only in the buffer. Ten element kinds hold Numbers,
// BigInt64 / BigUint64 BigInts (their content type: never mixed). The
// host is little-endian, DataView swaps for big-endian access. After any
// call into user code the buffer may be detached or resized: element
// pointers are recomputed, never kept across one.

#include "js_lib.h"

enum {
    T_ARRAY_BUFFER = NF_TYPED, T_AB_IS_VIEW, T_SPECIES, T_AB_BYTE_LENGTH, T_AB_MAX_BYTE_LENGTH, T_AB_RESIZABLE,
    T_AB_DETACHED, T_AB_SLICE, T_AB_RESIZE, T_AB_TRANSFER, T_AB_TRANSFER_FIXED, T_DETACH,
    T_AB_IMMUTABLE, T_AB_TRANSFER_IMMUTABLE, T_AB_SLICE_IMMUTABLE,
    T_TYPED_ARRAY, T_TA_CTOR, T_TA_FROM, T_TA_OF,
    T_U8_FROM_B64, T_U8_FROM_HEX, T_U8_TO_B64, T_U8_TO_HEX, T_U8_SET_B64, T_U8_SET_HEX,
    T_BUFFER, T_BYTE_LENGTH, T_BYTE_OFFSET, T_LENGTH, T_TO_STRING_TAG,
    T_AT, T_COPY_WITHIN, T_ENTRIES, T_EVERY, T_FILL, T_FILTER, T_FIND, T_FIND_INDEX, T_FIND_LAST, T_FIND_LAST_INDEX,
    T_FOR_EACH, T_INCLUDES, T_INDEX_OF, T_JOIN, T_KEYS, T_LAST_INDEX_OF, T_MAP, T_REDUCE, T_REDUCE_RIGHT, T_REVERSE,
    T_SET, T_SLICE, T_SOME, T_SORT, T_SUBARRAY, T_TO_LOCALE_STRING, T_TO_REVERSED, T_TO_SORTED, T_VALUES, T_WITH,
    T_DATA_VIEW, T_DV_BUFFER, T_DV_BYTE_LENGTH, T_DV_BYTE_OFFSET,
    T_DV_GET,  // + kind: getInt8 .. getFloat64
    T_DV_SET = T_DV_GET + JS_TA_COUNT,
    T_END = T_DV_SET + JS_TA_COUNT,
};

#define MAX_BYTES ((uint64_t) 1 << 30)  // larger allocations are a RangeError

static const uint8_t g_esize[JS_TA_COUNT] = {1, 1, 1, 2, 2, 4, 4, 2, 4, 8, 8, 8};
static const char g_names[] = "Int8Array\0Uint8Array\0Uint8ClampedArray\0Int16Array\0Uint16Array\0Int32Array\0"
                              "Uint32Array\0Float16Array\0Float32Array\0Float64Array\0BigInt64Array\0BigUint64Array";
static const char g_dv[] = "Int8\0Uint8\0Uint8\0Int16\0Uint16\0Int32\0Uint32\0Float16\0Float32\0Float64\0BigInt64\0"
                           "BigUint64";

static bool big_kind(uint32_t k) {
    return k >= JS_TA_BIGINT64;
}

static const char* nth(const char* list, uint32_t k) {
    while (k--) {
        while (*list) list++;
        list++;
    }
    return list;
}

static js_typed_array* as_view(jsv v, uint32_t cls) {
    return jsv_is_obj(v) && OBJ(v)->h.cls == cls ? (js_typed_array*) OBJ(v) : 0;
}

static js_array_buffer* as_buffer(jsv v) {
    return jsv_is_obj(v) && OBJ(v)->h.cls == JS_CLASS_ARRAY_BUFFER ? (js_array_buffer*) OBJ(v) : 0;
}

static js_array_buffer* buf_of(js_typed_array* t) {
    return (js_array_buffer*) OBJ(t->buffer);
}

// ---- number conversions ----

static double pow2i(int e) {  // 2^e, -1022 <= e <= 1023
    union { uint64_t u; double d; } x = {(uint64_t) (e + 1023) << 52};
    return x.d;
}

static double half_to_double(uint16_t h) {
    int e = (h >> 10) & 0x1F;
    double m = h & 0x3FF, v;
    if (e == 0) v = m * pow2i(-24);
    else if (e == 31) v = m ? 0.0 / 0.0 : 1.0 / 0.0;
    else v = (1024 + m) * pow2i(e - 25);
    return (h & 0x8000) ? -v : v;
}

// M >> s rounded to nearest, ties to even
static uint64_t shr_rne(uint64_t m, int s) {
    if (s <= 0) return m;
    if (s >= 64) return 0;
    uint64_t q = m >> s, rem = m & (((uint64_t) 1 << s) - 1), half = (uint64_t) 1 << (s - 1);
    if (rem > half || (rem == half && (q & 1))) q++;
    return q;
}

static uint16_t double_to_half(double d) {
    union { double d; uint64_t u; } x = {d};
    uint16_t sign = (uint16_t) ((x.u >> 48) & 0x8000);
    int be = (int) ((x.u >> 52) & 0x7FF);
    uint64_t mant = x.u & (((uint64_t) 1 << 52) - 1);
    if (be == 0x7FF) return sign | (mant ? 0x7E00 : 0x7C00);
    if (be == 0) return sign;  // a double subnormal is far below half precision
    int e = be - 1023;
    uint64_t m = mant | ((uint64_t) 1 << 52);
    if (e >= -14) {
        uint64_t q = shr_rne(m, 42);  // 11 bits with the implicit one
        if (q >> 11) {
            q >>= 1;
            e++;
        }
        if (e > 15) return sign | 0x7C00;
        return sign | (uint16_t) ((e + 15) << 10) | (uint16_t) (q & 0x3FF);
    }
    return sign | (uint16_t) shr_rne(m, 28 - e);  // subnormal (may round up to the smallest normal)
}

double js_f16round(double d) { return half_to_double(double_to_half(d)); }

static uint32_t to_u32(double d) {
    if (d != d || d - d != 0) return 0;
    double m = js_fmod(js_trunc(d), 4294967296.0);
    if (m < 0) m += 4294967296.0;
    return (uint32_t) m;
}

static uint8_t to_u8_clamp(double d) {
    if (!(d > 0)) return 0;
    if (d >= 255) return 255;
    double f = js_floor(d);
    if (f + 0.5 < d) return (uint8_t) (f + 1);
    if (d < f + 0.5) return (uint8_t) f;
    return (uint8_t) ((uint32_t) f % 2 ? f + 1 : f);
}

static double raw_get(const uint8_t* p, uint32_t kind) {
    switch (kind) {
    case JS_TA_INT8: return (int8_t) p[0];
    case JS_TA_UINT8: case JS_TA_UINT8C: return p[0];
    case JS_TA_INT16: { int16_t v; __builtin_memcpy(&v, p, 2); return v; }
    case JS_TA_UINT16: { uint16_t v; __builtin_memcpy(&v, p, 2); return v; }
    case JS_TA_INT32: { int32_t v; __builtin_memcpy(&v, p, 4); return v; }
    case JS_TA_UINT32: { uint32_t v; __builtin_memcpy(&v, p, 4); return v; }
    case JS_TA_FLOAT16: { uint16_t v; __builtin_memcpy(&v, p, 2); return half_to_double(v); }
    case JS_TA_FLOAT32: { float v; __builtin_memcpy(&v, p, 4); return v; }
    default: { double v; __builtin_memcpy(&v, p, 8); return v; }
    }
}

static void raw_set(uint8_t* p, uint32_t kind, double d) {
    switch (kind) {
    case JS_TA_INT8: case JS_TA_UINT8: p[0] = (uint8_t) to_u32(d); break;
    case JS_TA_UINT8C: p[0] = to_u8_clamp(d); break;
    case JS_TA_INT16: case JS_TA_UINT16: { uint16_t v = (uint16_t) to_u32(d); __builtin_memcpy(p, &v, 2); break; }
    case JS_TA_INT32: case JS_TA_UINT32: { uint32_t v = to_u32(d); __builtin_memcpy(p, &v, 4); break; }
    case JS_TA_FLOAT16: { uint16_t v = double_to_half(d); __builtin_memcpy(p, &v, 2); break; }
    case JS_TA_FLOAT32: { float v = (float) d; __builtin_memcpy(p, &v, 4); break; }
    default: __builtin_memcpy(p, &d, 8); break;
    }
}

// ---- views: bounds (IsTypedArrayOutOfBounds, IsViewOutOfBounds, TypedArrayLength) ----

static uint64_t view_unit(js_object* o) {
    return o->h.cls == JS_CLASS_TYPED_ARRAY ? g_esize[((js_typed_array*) o)->kind] : 1;
}

static bool view_oob(js_object* o) {
    js_typed_array* t = (js_typed_array*) o;
    js_array_buffer* b = buf_of(t);
    if (b->detached || t->offset > b->len) return true;
    return !t->tracking && t->offset + t->length * view_unit(o) > b->len;
}

bool js_ta_length_oob(js_object* o) {
    return view_oob(o);
}

uint64_t js_ta_length(js_object* o) {
    if (view_oob(o)) return 0;
    js_typed_array* t = (js_typed_array*) o;
    return t->tracking ? (buf_of(t)->len - t->offset) / view_unit(o) : t->length;
}

bool js_ta_immutable(js_object* o) {
    return buf_of((js_typed_array*) o)->immutable;
}

bool js_ta_fixed(js_object* o) {
    js_typed_array* t = (js_typed_array*) o;
    return !t->tracking && !buf_of(t)->resizable;
}

bool js_ta_numeric_key(js_vm* vm, jsv key, double* idx) {
    if (jsv_is_num(key)) {
        *idx = jsv_num(key);
        return true;
    }
    if (!jsv_is_str(key)) return false;
    js_string* s = (js_string*) jsv_ptr(key);
    if (!s->len) return false;
    uint16_t c = s->u[0];
    if (!((c >= '0' && c <= '9') || c == '-' || c == 'I' || c == 'N')) return false;
    if (s->len == 2 && c == '-' && s->u[1] == '0') {
        *idx = -0.0;
        return true;
    }
    double d = js_str_to_num(s->u, s->len);
    jsv back = js_num_to_str(vm, d);
    if (back == JSV_UNDEF || !js_str_eq(back, key)) return false;
    *idx = d;
    return true;
}

bool js_ta_valid(js_object* o, double idx) {
    if (idx != js_trunc(idx) || (idx == 0 && 1 / idx < 0)) return false;
    return idx >= 0 && idx < (double) js_ta_length(o);
}

static uint8_t* elem_ptr(js_object* o, uint64_t i) {
    js_typed_array* t = (js_typed_array*) o;
    return buf_of(t)->data + t->offset + i * g_esize[t->kind];
}

// an element's value (a new BigInt for the 64-bit kinds)
static jsv read_elem(js_vm* vm, const uint8_t* p, uint32_t kind) {
    if (big_kind(kind)) {
        uint64_t v;
        __builtin_memcpy(&v, p, 8);
        return kind == JS_TA_BIGINT64 ? js_big_from_i64(vm, (int64_t) v) : js_big_from_u64(vm, v, false);
    }
    return jsv_from_num(raw_get(p, kind));
}

// v already converted for the kind (a Number, or a BigInt)
static void write_elem(uint8_t* p, uint32_t kind, jsv v) {
    if (big_kind(kind)) {
        uint64_t u = js_big_to_u64(v);
        __builtin_memcpy(p, &u, 8);
    } else {
        raw_set(p, kind, jsv_num(v));
    }
}

// ToNumber, or ToBigInt for a BigInt kind
static int conv(js_vm* vm, uint32_t kind, jsv v, jsv* out) {
    if (big_kind(kind)) return js_to_bigint(vm, v, out);
    double d;
    if (js_to_number(vm, v, &d) < 0) return -1;
    *out = jsv_from_num(d);
    return 0;
}

jsv js_ta_get(js_vm* vm, js_object* o, uint64_t i) {
    return read_elem(vm, elem_ptr(o, i), ((js_typed_array*) o)->kind);
}

int js_ta_set(js_vm* vm, js_object* o, double idx, jsv v) {
    uint32_t kind = ((js_typed_array*) o)->kind;
    jsv c;
    if (conv(vm, kind, v, &c) < 0) return -1;
    if (js_ta_valid(o, idx)) write_elem(elem_ptr(o, (uint64_t) idx), kind, c);
    return 0;
}

// Get(O, k) on a typed array: undefined past its (current) length
static jsv tget(js_vm* vm, js_object* o, uint64_t i) {
    return js_ta_valid(o, (double) i) ? js_ta_get(vm, o, i) : JSV_UNDEF;
}

// copies one element between kinds of the same content type
static void copy_elem(uint8_t* dst, uint32_t dk, const uint8_t* src, uint32_t sk) {
    if (big_kind(dk) || dk == sk) __builtin_memcpy(dst, src, g_esize[dk]);
    else raw_set(dst, dk, raw_get(src, sk));
}

// ---- creation ----

static int to_index(js_vm* vm, jsv v, uint64_t* out) {
    double d = 0;
    if (v != JSV_UNDEF && js_to_integer(vm, v, &d) < 0) return -1;
    if (d < 0 || d > 9007199254740991.0) return js_throw_error(vm, JS_ERR_RANGE, "Invalid index");
    *out = (uint64_t) d;
    return 0;
}

static jsv new_buffer(js_vm* vm, js_object* proto, uint64_t len, uint64_t max_len, bool resizable) {
    if (max_len > MAX_BYTES) {
        js_throw_error(vm, JS_ERR_RANGE, "Array buffer allocation failed");
        return JSV_UNDEF;
    }
    js_array_buffer* b = (js_array_buffer*) js_obj_new(vm, proto, JS_CLASS_ARRAY_BUFFER, sizeof(js_array_buffer));
    if (!b) return lib_oom(vm), JSV_UNDEF;
    b->data = (uint8_t*) js_buf_alloc(vm, max_len ? max_len : 1);
    if (!b->data) return lib_oom(vm), JSV_UNDEF;
    b->len = len;
    b->max_len = max_len;
    b->resizable = resizable;
    return mk_obj(b);
}

static void detach(js_vm* vm, js_array_buffer* b) {
    js_buf_free(vm, b->data);
    b->data = 0;
    b->len = b->max_len = 0;
    b->detached = true;
}

jsv js_array_buffer_from(js_vm* vm, const uint8_t* data, uint64_t len) {
    jsv b = new_buffer(vm, vm->proto[JS_PROTO_ARRAY_BUFFER], len, len, false);
    if (b == JSV_UNDEF) return b;
    uint8_t* d = ((js_array_buffer*) OBJ(b))->data;
    for (uint64_t i = 0; i < len; i++) d[i] = data[i];
    return b;
}

#define ta_ctor_proto(vm, kind) (JS_PROTO_TA_FIRST + (int) (kind))

// a typed array of kind over buffer
static jsv new_view(js_vm* vm, js_object* proto, uint32_t cls, uint32_t kind, jsv buffer, uint64_t offset, uint64_t length,
                    bool tracking) {
    js_typed_array* t = (js_typed_array*) js_obj_new(vm, proto, cls, sizeof(js_typed_array));
    if (!t) return lib_oom(vm), JSV_UNDEF;
    t->buffer = buffer;
    t->kind = kind;
    t->offset = offset;
    t->length = length;
    t->tracking = tracking;
    return mk_obj(t);
}

jsv js_uint8_array_of(js_vm* vm, jsv buffer) {
    js_array_buffer* b = as_buffer(buffer);
    return new_view(vm, vm->proto[ta_ctor_proto(vm, JS_TA_UINT8)], JS_CLASS_TYPED_ARRAY, JS_TA_UINT8, buffer, 0, b->len, false);
}

static jsv alloc_ta(js_vm* vm, js_object* proto, uint32_t kind, uint64_t len) {
    if (len > MAX_BYTES / g_esize[kind]) {
        js_throw_error(vm, JS_ERR_RANGE, "Invalid typed array length");
        return JSV_UNDEF;
    }
    uint64_t bytes = len * g_esize[kind];
    jsv b = new_buffer(vm, vm->proto[JS_PROTO_ARRAY_BUFFER], bytes, bytes, false);
    if (b == JSV_UNDEF) return b;
    return new_view(vm, proto, JS_CLASS_TYPED_ARRAY, kind, b, 0, len, false);
}

// ValidateTypedArray
static int validate(js_vm* vm, jsv v, js_object** out, uint64_t* len) {
    if (!as_view(v, JS_CLASS_TYPED_ARRAY)) return lib_type_error(vm, "not a typed array");
    if (view_oob(OBJ(v))) return lib_type_error(vm, "typed array is detached or out of bounds");
    *out = OBJ(v);
    if (len) *len = js_ta_length(OBJ(v));
    return 0;
}

// ValidateTypedArray with access mode write: not over an immutable buffer
static int validate_write(js_vm* vm, jsv v, js_object** out, uint64_t* len) {
    if (validate(vm, v, out, len) < 0) return -1;
    if (js_ta_immutable(*out)) return lib_type_error(vm, "typed array is backed by an immutable ArrayBuffer");
    return 0;
}

static int species_ctor(js_vm* vm, jsv o, jsv def, jsv* out) {
    jsv c, s;
    if (js_get(vm, o, JS_A(vm, JS_ATOM_CONSTRUCTOR), o, &c) < 0) return -1;
    if (c == JSV_UNDEF) {
        *out = def;
        return 0;
    }
    if (!jsv_is_obj(c)) return lib_type_error(vm, "constructor is not an object");
    if (js_get(vm, c, vm->sym[JS_SYM_SPECIES], c, &s) < 0) return -1;
    if (jsv_is_nullish(s)) {
        *out = def;
        return 0;
    }
    if (!js_is_constructor(s)) return lib_type_error(vm, "species is not a constructor");
    *out = s;
    return 0;
}

// TypedArrayCreateFromConstructor: one numeric argument checks the length;
// a result to be written to (everything but subarray) can't be immutable
static int ta_create(js_vm* vm, jsv c, uint32_t argc, const jsv* argv, jsv* out) {
    if (js_construct(vm, c, argc, argv, c, out) < 0) return -1;
    js_object* t;
    uint64_t len;
    if ((argc == 1 ? validate_write : validate)(vm, *out, &t, &len) < 0) return -1;
    if (argc == 1 && jsv_is_num(argv[0]) && (double) len < jsv_num(argv[0]))
        return lib_type_error(vm, "typed array too short");
    return 0;
}

// TypedArraySpeciesCreate
static int ta_species(js_vm* vm, js_object* ex, uint32_t argc, const jsv* argv, jsv* out) {
    uint32_t kind = ((js_typed_array*) ex)->kind;
    jsv c;
    if (species_ctor(vm, mk_obj(ex), mk_obj(vm->ctor[ta_ctor_proto(vm, kind)]), &c) < 0) return -1;
    return ta_create(vm, c, argc, argv, out);
}

static jsv ta_same_type(js_vm* vm, js_object* ex, uint64_t len) {
    uint32_t kind = ((js_typed_array*) ex)->kind;
    return alloc_ta(vm, vm->proto[ta_ctor_proto(vm, kind)], kind, len);
}

// the typed array constructors (23.2.5.1)
static int construct(js_vm* vm, uint32_t kind, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    if (new_target == JSV_UNDEF) return lib_type_error(vm, "Constructor requires 'new'");
    js_object* proto;
    jsv a0 = ARG(0);
    uint32_t es = g_esize[kind];
    if (!jsv_is_obj(a0)) {
        // ToIndex before the prototype is read
        uint64_t n;
        if (to_index(vm, a0, &n) < 0) return -1;
        if (js_get_prototype_from_ctor(vm, new_target, ta_ctor_proto(vm, kind), &proto) < 0) return -1;
        *out = alloc_ta(vm, proto, kind, n);
        return *out == JSV_UNDEF ? -1 : 0;
    }
    if (js_get_prototype_from_ctor(vm, new_target, ta_ctor_proto(vm, kind), &proto) < 0) return -1;
    js_array_buffer* b = as_buffer(a0);
    if (b) {
        uint64_t off, n = 0;
        if (to_index(vm, ARG(1), &off) < 0) return -1;
        if (off % es) return js_throw_error(vm, JS_ERR_RANGE, "start offset must be a multiple of the element size");
        bool has_len = ARG(2) != JSV_UNDEF;
        if (has_len && to_index(vm, ARG(2), &n) < 0) return -1;
        if (b->detached) return lib_type_error(vm, "ArrayBuffer is detached");
        uint64_t bl = b->len;
        if (!has_len && b->resizable) {
            if (off > bl) return js_throw_error(vm, JS_ERR_RANGE, "start offset is outside the buffer");
            *out = new_view(vm, proto, JS_CLASS_TYPED_ARRAY, kind, a0, off, 0, true);
            return *out == JSV_UNDEF ? -1 : 0;
        }
        if (!has_len) {
            if (bl % es) return js_throw_error(vm, JS_ERR_RANGE, "buffer length must be a multiple of the element size");
            if (off > bl) return js_throw_error(vm, JS_ERR_RANGE, "start offset is outside the buffer");
            n = (bl - off) / es;
        } else if (off + n * es > bl) {
            return js_throw_error(vm, JS_ERR_RANGE, "length is outside the buffer");
        }
        *out = new_view(vm, proto, JS_CLASS_TYPED_ARRAY, kind, a0, off, n, false);
        return *out == JSV_UNDEF ? -1 : 0;
    }
    if (as_view(a0, JS_CLASS_TYPED_ARRAY)) {
        js_object* src = OBJ(a0);
        if (view_oob(src)) return lib_type_error(vm, "source typed array is detached or out of bounds");
        uint64_t n = js_ta_length(src);
        jsv r = alloc_ta(vm, proto, kind, n);
        if (r == JSV_UNDEF) return -1;
        uint32_t sk = ((js_typed_array*) src)->kind;
        if (big_kind(sk) != big_kind(kind)) return lib_type_error(vm, "Content types of the typed arrays differ");
        for (uint64_t i = 0; i < n; i++) copy_elem(elem_ptr(OBJ(r), i), kind, elem_ptr(src, i), sk);
        *out = r;
        return 0;
    }
    // an iterable, else an array-like
    jsv m;
    if (js_get(vm, a0, vm->sym[JS_SYM_ITERATOR], a0, &m) < 0) return -1;
    jsv list = a0;
    if (!jsv_is_nullish(m)) {
        if (!js_is_callable(m)) return lib_type_error(vm, "Symbol.iterator is not a function");
        jsv iter, next, v;
        bool done;
        list = js_array_new(vm, 0);
        if (list == JSV_UNDEF) return lib_oom(vm);
        if (js_call(vm, m, a0, 0, 0, &iter) < 0) return -1;
        if (!jsv_is_obj(iter)) return lib_type_error(vm, "iterator is not an object");
        if (js_get(vm, iter, JS_A(vm, JS_ATOM_NEXT), iter, &next) < 0) return -1;
        for (;;) {
            if (js_iter_step(vm, iter, next, &v, &done) < 0) return -1;
            if (done) break;
            if (!js_array_push(vm, OBJ(list), v)) return lib_oom(vm);
        }
    }
    double n;
    if (lib_length(vm, list, &n) < 0) return -1;
    jsv r = alloc_ta(vm, proto, kind, (uint64_t) n);
    if (r == JSV_UNDEF) return -1;
    *out = r;
    for (double k = 0; k < n; k++) {
        jsv v;
        if (lib_get_index(vm, list, k, &v) < 0 || js_ta_set(vm, OBJ(r), k, v) < 0) return -1;
    }
    return 0;
}

// ---- %TypedArray%.prototype methods ----

static int rel_index(js_vm* vm, jsv v, double len, double def, double* out) {
    double r = def;
    if (v != JSV_UNDEF && js_to_integer(vm, v, &r) < 0) return -1;
    if (r < 0) r = r + len < 0 ? 0 : r + len;
    else if (r > len) r = len;
    *out = r;
    return 0;
}

static int array_iter(js_vm* vm, jsv o, uint32_t kind, jsv* out) {
    js_for_in* it = (js_for_in*) js_obj_new(vm, vm->proto[JS_PROTO_ARRAY_ITERATOR], JS_CLASS_ARRAY_ITERATOR, sizeof(js_for_in));
    if (!it) return lib_oom(vm);
    it->obj = o;
    it->keys = it->visited = JSV_UNDEF;
    it->pos = 0;
    it->pad = kind;
    *out = mk_obj(it);
    return 0;
}

// SortCompare for numbers: -0 before +0, NaN last
static int num_cmp(double x, double y) {
    if (x != x) return y != y ? 0 : 1;
    if (y != y) return -1;
    if (x < y) return -1;
    if (x > y) return 1;
    if (x == 0 && y == 0) {
        bool nx = 1 / x < 0, ny = 1 / y < 0;
        return nx == ny ? 0 : nx ? -1 : 1;
    }
    return 0;
}

static int cmp_values(js_vm* vm, jsv cmp, jsv a, jsv b, int* out) {
    if (cmp == JSV_UNDEF) {
        *out = jsv_is_big(a) ? js_big_cmp(a, b) : num_cmp(jsv_num(a), jsv_num(b));
        return 0;
    }
    jsv args[2] = {a, b}, r;
    double d;
    if (js_call(vm, cmp, JSV_UNDEF, 2, args, &r) < 0 || js_to_number(vm, r, &d) < 0) return -1;
    *out = d < 0 ? -1 : d > 0 ? 1 : 0;
    return 0;
}

// stable merge sort of v[0..n) (tmp: n more)
static int sort_values(js_vm* vm, jsv cmp, jsv* v, jsv* tmp, uint64_t n) {
    for (uint64_t w = 1; w < n; w *= 2) {
        for (uint64_t lo = 0; lo < n; lo += 2 * w) {
            uint64_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n, i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                int c;
                if (cmp_values(vm, cmp, v[j], v[i], &c) < 0) return -1;
                tmp[k++] = c < 0 ? v[j++] : v[i++];
            }
            while (i < mid) tmp[k++] = v[i++];
            while (j < hi) tmp[k++] = v[j++];
        }
        for (uint64_t i = 0; i < n; i++) v[i] = tmp[i];
    }
    return 0;
}

// the values of a typed array in a JS array (kept reachable while sorting calls out)
static jsv values_of(js_vm* vm, js_object* o, uint64_t len, uint64_t extra) {
    jsv a = js_array_new(vm, 0);
    if (a == JSV_UNDEF) return a;
    for (uint64_t i = 0; i < len + extra; i++)
        if (!js_array_push(vm, OBJ(a), i < len ? tget(vm, o, i) : JSV_UNDEF)) return JSV_UNDEF;
    return a;
}

static int callback_loop(js_vm* vm, uint32_t id, js_object* o, uint64_t len, jsv cb, jsv this_arg, jsv* out) {
    bool last = id == T_FIND_LAST || id == T_FIND_LAST_INDEX;
    jsv ov = mk_obj(o);
    for (uint64_t n = 0; n < len; n++) {
        uint64_t k = last ? len - 1 - n : n;
        jsv v = tget(vm, o, k), r;
        jsv args[3] = {v, jsv_from_num((double) k), ov};
        if (js_call(vm, cb, this_arg, 3, args, &r) < 0) return -1;
        bool t = js_to_bool(r);
        switch (id) {
        case T_EVERY: if (!t) { *out = JSV_FALSE; return 0; } break;
        case T_SOME: if (t) { *out = JSV_TRUE; return 0; } break;
        case T_FIND: case T_FIND_LAST: if (t) { *out = v; return 0; } break;
        case T_FIND_INDEX: case T_FIND_LAST_INDEX: if (t) { *out = jsv_from_num((double) k); return 0; } break;
        default: break;
        }
    }
    switch (id) {
    case T_EVERY: *out = JSV_TRUE; break;
    case T_SOME: *out = JSV_FALSE; break;
    case T_FIND_INDEX: case T_FIND_LAST_INDEX: *out = jsv_from_num(-1); break;
    default: *out = JSV_UNDEF; break;
    }
    return 0;
}

// %TypedArray%.prototype.set(source, offset)
static int ta_set_from(js_vm* vm, js_object* t, jsv src, jsv offv) {
    double off;
    if (js_to_integer(vm, offv, &off) < 0) return -1;
    if (off < 0) return js_throw_error(vm, JS_ERR_RANGE, "offset is out of bounds");
    if (view_oob(t)) return lib_type_error(vm, "typed array is detached or out of bounds");
    double tlen = (double) js_ta_length(t);
    uint32_t tk = ((js_typed_array*) t)->kind;
    if (as_view(src, JS_CLASS_TYPED_ARRAY)) {
        js_object* s = OBJ(src);
        if (view_oob(s)) return lib_type_error(vm, "source typed array is detached or out of bounds");
        uint64_t slen = js_ta_length(s);
        if ((double) slen + off > tlen) return js_throw_error(vm, JS_ERR_RANGE, "source is too large");
        uint32_t sk = ((js_typed_array*) s)->kind;
        if (big_kind(sk) != big_kind(tk)) return lib_type_error(vm, "Content types of the typed arrays differ");
        uint64_t o = (uint64_t) off;
        if (buf_of((js_typed_array*) s) == buf_of((js_typed_array*) t) && sk != tk) {
            // the same memory, another kind: read everything first
            jsv vals = values_of(vm, s, slen, 0);
            if (vals == JSV_UNDEF) return lib_oom(vm);
            for (uint64_t i = 0; i < slen; i++) write_elem(elem_ptr(t, o + i), tk, OBJ(vals)->elems[i]);
            return 0;
        }
        if (sk == tk) {
            uint8_t* dst = elem_ptr(t, o);
            uint8_t* sp = elem_ptr(s, 0);
            uint64_t bytes = slen * g_esize[tk];
            if (dst < sp) for (uint64_t i = 0; i < bytes; i++) dst[i] = sp[i];
            else for (uint64_t i = bytes; i-- > 0;) dst[i] = sp[i];
            return 0;
        }
        for (uint64_t i = 0; i < slen; i++) copy_elem(elem_ptr(t, o + i), tk, elem_ptr(s, i), sk);
        return 0;
    }
    jsv so;
    double slen;
    if (js_to_object(vm, src, &so) < 0 || lib_length(vm, so, &slen) < 0) return -1;
    if (slen + off > tlen) return js_throw_error(vm, JS_ERR_RANGE, "source is too large");
    for (double k = 0; k < slen; k++) {
        jsv v;
        if (lib_get_index(vm, so, k, &v) < 0 || js_ta_set(vm, t, off + k, v) < 0) return -1;
    }
    return 0;
}

static int proto_method(js_vm* vm, uint32_t id, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    jsv a0 = ARG(0), a1 = ARG(1);
    js_object* o;
    uint64_t len;
    if (id == T_SUBARRAY) {
        // no ValidateTypedArray: a detached or out-of-bounds source has length 0
        if (!as_view(this_val, JS_CLASS_TYPED_ARRAY)) return lib_type_error(vm, "not a typed array");
        o = OBJ(this_val);
        len = js_ta_length(o);
    } else if (id == T_FILL || id == T_REVERSE || id == T_SET || id == T_SORT || id == T_COPY_WITHIN) {
        if (validate_write(vm, this_val, &o, &len) < 0) return -1;
    } else if (validate(vm, this_val, &o, &len) < 0) {
        return -1;
    }
    uint32_t kind = ((js_typed_array*) o)->kind;
    double dl = (double) len;
    switch (id) {
    case T_AT: {
        double k;
        if (js_to_integer(vm, a0, &k) < 0) return -1;
        if (k < 0) k += dl;
        *out = k < 0 || k >= dl ? JSV_UNDEF : tget(vm, o, (uint64_t) k);
        return 0;
    }
    case T_ENTRIES: case T_KEYS: case T_VALUES:
        return array_iter(vm, this_val, id == T_KEYS ? 0 : id == T_VALUES ? 1 : 2, out);
    case T_EVERY: case T_SOME: case T_FIND: case T_FIND_INDEX: case T_FIND_LAST: case T_FIND_LAST_INDEX: case T_FOR_EACH:
        if (!js_is_callable(a0)) return lib_type_error(vm, "callback is not a function");
        return callback_loop(vm, id, o, len, a0, a1, out);
    case T_FILL: {
        double s, e;
        jsv d;
        if (conv(vm, kind, a0, &d) < 0 || rel_index(vm, a1, dl, 0, &s) < 0 || rel_index(vm, ARG(2), dl, dl, &e) < 0)
            return -1;
        if (view_oob(o)) return lib_type_error(vm, "typed array is detached or out of bounds");
        double now = (double) js_ta_length(o);
        if (e > now) e = now;
        for (double k = s; k < e; k++) write_elem(elem_ptr(o, (uint64_t) k), kind, d);
        *out = this_val;
        return 0;
    }
    case T_FILTER: case T_MAP: {
        if (!js_is_callable(a0)) return lib_type_error(vm, "callback is not a function");
        jsv kept = js_array_new(vm, 0), r;
        if (kept == JSV_UNDEF) return lib_oom(vm);
        if (id == T_MAP) {
            jsv n = jsv_from_num(dl);
            if (ta_species(vm, o, 1, &n, &r) < 0) return -1;
        }
        for (uint64_t k = 0; k < len; k++) {
            jsv v = tget(vm, o, k), m;
            jsv args[3] = {v, jsv_from_num((double) k), this_val};
            if (js_call(vm, a0, a1, 3, args, &m) < 0) return -1;
            if (id == T_MAP) {
                if (js_set(vm, r, jsv_from_num((double) k), m, r, true) < 0) return -1;
            } else if (js_to_bool(m) && !js_array_push(vm, OBJ(kept), v)) {
                return lib_oom(vm);
            }
        }
        if (id == T_FILTER) {
            uint32_t n = OBJ(kept)->elen;
            jsv nv = jsv_from_num(n);
            if (ta_species(vm, o, 1, &nv, &r) < 0) return -1;
            for (uint32_t i = 0; i < n; i++)
                if (js_set(vm, r, jsv_from_num(i), OBJ(kept)->elems[i], r, true) < 0) return -1;
        }
        *out = r;
        return 0;
    }
    case T_INCLUDES: case T_INDEX_OF: case T_LAST_INDEX_OF: {
        bool last = id == T_LAST_INDEX_OF;
        *out = id == T_INCLUDES ? JSV_FALSE : jsv_from_num(-1);
        if (len == 0) return 0;
        double n = last ? dl - 1 : 0;
        if (argc > 1 && js_to_integer(vm, a1, &n) < 0) return -1;
        if (last) {
            if (n < 0) n += dl;
            if (n >= dl) n = dl - 1;
            for (double k = n; k >= 0; k--) {
                if (!js_ta_valid(o, k)) continue;
                if (js_strict_eq(js_ta_get(vm, o, (uint64_t) k), a0)) {
                    *out = jsv_from_num(k);
                    return 0;
                }
            }
            return 0;
        }
        if (n < 0) n = n + dl < 0 ? 0 : n + dl;
        for (double k = n; k < dl; k++) {
            if (id == T_INCLUDES) {
                if (js_same_value_zero(tget(vm, o, (uint64_t) k), a0)) {
                    *out = JSV_TRUE;
                    return 0;
                }
            } else if (js_ta_valid(o, k) && js_strict_eq(js_ta_get(vm, o, (uint64_t) k), a0)) {
                *out = jsv_from_num(k);
                return 0;
            }
        }
        return 0;
    }
    case T_JOIN: case T_TO_LOCALE_STRING: {
        jsv sep = lib_str(vm, ","), res = JS_A(vm, JS_ATOM_EMPTY);
        if (id == T_JOIN && a0 != JSV_UNDEF && js_to_string(vm, a0, &sep) < 0) return -1;
        for (uint64_t k = 0; k < len; k++) {
            if (k && (res = js_str_concat(vm, res, sep)) == JSV_UNDEF) return lib_oom(vm);
            jsv v = tget(vm, o, k), s;
            if (v == JSV_UNDEF) continue;
            if (id == T_TO_LOCALE_STRING) {
                jsv f;
                if (js_get(vm, v, lib_atom(vm, "toLocaleString"), v, &f) < 0) return -1;
                if (!js_is_callable(f)) return lib_type_error(vm, "toLocaleString is not a function");
                if (js_call(vm, f, v, 0, 0, &v) < 0) return -1;
            }
            if (js_to_string(vm, v, &s) < 0) return -1;
            if ((res = js_str_concat(vm, res, s)) == JSV_UNDEF) return lib_oom(vm);
        }
        *out = res;
        return 0;
    }
    case T_REDUCE: case T_REDUCE_RIGHT: {
        if (!js_is_callable(a0)) return lib_type_error(vm, "callback is not a function");
        bool right = id == T_REDUCE_RIGHT;
        uint64_t k = 0;
        jsv acc;
        if (argc > 1) {
            acc = a1;
        } else {
            if (!len) return lib_type_error(vm, "Reduce of empty array with no initial value");
            acc = tget(vm, o, right ? len - 1 : 0);
            k = 1;
        }
        for (; k < len; k++) {
            uint64_t i = right ? len - 1 - k : k;
            jsv args[4] = {acc, tget(vm, o, i), jsv_from_num((double) i), this_val};
            if (js_call(vm, a0, JSV_UNDEF, 4, args, &acc) < 0) return -1;
        }
        *out = acc;
        return 0;
    }
    case T_REVERSE: {
        uint32_t es = g_esize[kind];
        for (uint64_t lo = 0, hi = len ? len - 1 : 0; lo < hi; lo++, hi--) {
            uint8_t* a = elem_ptr(o, lo);
            uint8_t* b = elem_ptr(o, hi);
            for (uint32_t i = 0; i < es; i++) {
                uint8_t t = a[i];
                a[i] = b[i];
                b[i] = t;
            }
        }
        *out = this_val;
        return 0;
    }
    case T_SET:
        if (ta_set_from(vm, o, a0, a1) < 0) return -1;
        return 0;
    case T_SLICE: {
        double s, e;
        if (rel_index(vm, a0, dl, 0, &s) < 0 || rel_index(vm, a1, dl, dl, &e) < 0) return -1;
        double count = e > s ? e - s : 0;
        jsv nv = jsv_from_num(count), r;
        if (ta_species(vm, o, 1, &nv, &r) < 0) return -1;
        if (count > 0) {
            if (view_oob(o)) return lib_type_error(vm, "typed array is detached or out of bounds");
            double now = (double) js_ta_length(o);
            if (e > now) e = now;
            js_object* t = OBJ(r);
            uint32_t rk = ((js_typed_array*) t)->kind;
            if (rk == kind) {
                // byte copy, bounded by both buffers
                uint32_t es = g_esize[kind];
                js_array_buffer* sb = buf_of((js_typed_array*) o);
                js_array_buffer* tb = buf_of((js_typed_array*) t);
                uint64_t from = ((js_typed_array*) o)->offset + (uint64_t) s * es;
                uint64_t to = ((js_typed_array*) t)->offset, limit = ((js_typed_array*) o)->offset + (uint64_t) e * es;
                for (; from < limit && to < tb->len; from++, to++) tb->data[to] = sb->data[from];
            } else {
                for (double k = s, n = 0; k < e; k++, n++)
                    if (js_set(vm, r, jsv_from_num(n), tget(vm, o, (uint64_t) k), r, true) < 0) return -1;
            }
        }
        *out = r;
        return 0;
    }
    case T_SORT: case T_TO_SORTED: {
        if (a0 != JSV_UNDEF && !js_is_callable(a0)) return lib_type_error(vm, "comparator is not a function");
        jsv vals = values_of(vm, o, len, len);
        if (vals == JSV_UNDEF) return lib_oom(vm);
        if (sort_values(vm, a0, OBJ(vals)->elems, OBJ(vals)->elems + len, len) < 0) return -1;
        jsv r = this_val;
        if (id == T_TO_SORTED) {
            r = ta_same_type(vm, o, len);
            if (r == JSV_UNDEF) return -1;
        }
        js_object* t = OBJ(r);
        for (uint64_t i = 0; i < len; i++)
            if (js_ta_valid(t, (double) i)) write_elem(elem_ptr(t, i), kind, OBJ(vals)->elems[i]);
        *out = r;
        return 0;
    }
    case T_SUBARRAY: {
        js_typed_array* t = (js_typed_array*) o;
        double src_len = (double) js_ta_length(o), s, e;
        if (rel_index(vm, a0, src_len, 0, &s) < 0) return -1;
        bool track = t->tracking && a1 == JSV_UNDEF;
        if (!track && rel_index(vm, a1, src_len, src_len, &e) < 0) return -1;
        uint32_t es = g_esize[kind];
        jsv args[3] = {t->buffer, jsv_from_num((double) t->offset + s * es), JSV_UNDEF};
        uint32_t n = 2;
        if (!track) {
            args[2] = jsv_from_num(e > s ? e - s : 0);
            n = 3;
        }
        jsv c;
        if (species_ctor(vm, this_val, mk_obj(vm->ctor[ta_ctor_proto(vm, kind)]), &c) < 0) return -1;
        return ta_create(vm, c, n, args, out);
    }
    case T_TO_REVERSED: case T_WITH: {
        double idx = 0;
        jsv d = JSV_UNDEF;
        if (id == T_WITH) {
            if (js_to_integer(vm, a0, &idx) < 0) return -1;
            if (idx < 0) idx += dl;
            if (conv(vm, kind, a1, &d) < 0) return -1;
            if (!js_ta_valid(o, idx)) return js_throw_error(vm, JS_ERR_RANGE, "Invalid typed array index");
        }
        jsv r = ta_same_type(vm, o, len);
        if (r == JSV_UNDEF) return -1;
        for (uint64_t k = 0; k < len; k++) {
            jsv v = d;
            if (id != T_WITH || (double) k != idx) v = tget(vm, o, id == T_WITH ? k : len - 1 - k);
            if (js_ta_set(vm, OBJ(r), (double) k, v) < 0) return -1;  // undefined past a shrunk length converts
        }
        *out = r;
        return 0;
    }
    case T_COPY_WITHIN: {
        double to, from, fin;
        if (rel_index(vm, a0, dl, 0, &to) < 0 || rel_index(vm, a1, dl, 0, &from) < 0 ||
            rel_index(vm, ARG(2), dl, dl, &fin) < 0)
            return -1;
        double count = fin - from < dl - to ? fin - from : dl - to;
        if (count > 0) {
            if (view_oob(o)) return lib_type_error(vm, "typed array is detached or out of bounds");
            uint64_t now = js_ta_length(o);
            uint32_t es = g_esize[kind];
            js_typed_array* t = (js_typed_array*) o;
            uint8_t* d = buf_of(t)->data;
            uint64_t limit = now * es + t->offset, tb = (uint64_t) to * es + t->offset,
                     fb = (uint64_t) from * es + t->offset, cb = (uint64_t) count * es;
            if (fb < tb && tb < fb + cb) {
                for (uint64_t i = cb; i-- > 0;)
                    if (fb + i < limit && tb + i < limit) d[tb + i] = d[fb + i];
            } else {
                for (uint64_t i = 0; i < cb; i++)
                    if (fb + i < limit && tb + i < limit) d[tb + i] = d[fb + i];
            }
        }
        *out = this_val;
        return 0;
    }
    }
    return lib_type_error(vm, "unknown typed array method");
}

// ---- DataView ----

static int dv_access(js_vm* vm, uint32_t id, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    bool set = id >= T_DV_SET;
    uint32_t kind = id - (set ? T_DV_SET : T_DV_GET);
    js_typed_array* v = as_view(this_val, JS_CLASS_DATA_VIEW);
    if (!v) return lib_type_error(vm, "not a DataView");
    if (set && buf_of(v)->immutable) return lib_type_error(vm, "DataView is backed by an immutable ArrayBuffer");
    uint64_t idx;
    jsv d = JSV_UNDEF;
    if (to_index(vm, ARG(0), &idx) < 0) return -1;
    if (set && conv(vm, kind, ARG(1), &d) < 0) return -1;
    bool little = js_to_bool(ARG(set ? 2 : 1));
    if (view_oob(&v->o)) return lib_type_error(vm, "DataView is detached or out of bounds");
    uint64_t size = js_ta_length(&v->o);
    uint32_t es = g_esize[kind];
    if (idx + es > size) return js_throw_error(vm, JS_ERR_RANGE, "Offset is outside the bounds of the DataView");
    uint8_t* p = buf_of(v)->data + v->offset + idx;
    uint8_t tmp[8];
    if (set) {
        write_elem(tmp, kind, d);
        for (uint32_t i = 0; i < es; i++) p[i] = tmp[little ? i : es - 1 - i];
        *out = JSV_UNDEF;
        return 0;
    }
    for (uint32_t i = 0; i < es; i++) tmp[i] = p[little ? i : es - 1 - i];
    *out = read_elem(vm, tmp, kind);
    return *out == JSV_UNDEF ? -1 : 0;
}

// ---- ArrayBuffer.prototype ----

static int buffer_method(js_vm* vm, uint32_t id, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    js_array_buffer* b = as_buffer(this_val);
    if (!b) return lib_type_error(vm, "not an ArrayBuffer");
    switch (id) {
    case T_AB_BYTE_LENGTH: *out = jsv_from_num((double) b->len); return 0;
    case T_AB_MAX_BYTE_LENGTH: *out = jsv_from_num((double) (b->resizable ? b->max_len : b->len)); return 0;
    case T_AB_RESIZABLE: *out = jsv_bool(b->resizable); return 0;
    case T_AB_DETACHED: *out = jsv_bool(b->detached); return 0;
    case T_AB_IMMUTABLE: *out = jsv_bool(b->immutable); return 0;
    case T_AB_SLICE_IMMUTABLE: {
        if (b->detached) return lib_type_error(vm, "ArrayBuffer is detached");
        double len = (double) b->len, s, e;
        if (rel_index(vm, ARG(0), len, 0, &s) < 0 || rel_index(vm, ARG(1), len, len, &e) < 0) return -1;
        double n = e > s ? e - s : 0;
        if (b->detached) return lib_type_error(vm, "ArrayBuffer is detached");
        if (s + n > (double) b->len) return js_throw_error(vm, JS_ERR_RANGE, "ArrayBuffer shrank below the slice");
        jsv r = new_buffer(vm, vm->proto[JS_PROTO_ARRAY_BUFFER], (uint64_t) n, (uint64_t) n, false);
        if (r == JSV_UNDEF) return -1;
        js_array_buffer* nb = (js_array_buffer*) OBJ(r);
        for (uint64_t i = 0; i < (uint64_t) n; i++) nb->data[i] = b->data[(uint64_t) s + i];
        nb->immutable = true;
        *out = r;
        return 0;
    }
    case T_AB_RESIZE: {
        if (!b->resizable) return lib_type_error(vm, "ArrayBuffer is not resizable");
        uint64_t n;
        if (to_index(vm, ARG(0), &n) < 0) return -1;
        if (b->detached) return lib_type_error(vm, "ArrayBuffer is detached");
        if (n > b->max_len) return js_throw_error(vm, JS_ERR_RANGE, "new length exceeds maxByteLength");
        for (uint64_t i = b->len; i < n; i++) b->data[i] = 0;
        b->len = n;
        *out = JSV_UNDEF;
        return 0;
    }
    case T_AB_SLICE: {
        if (b->detached) return lib_type_error(vm, "ArrayBuffer is detached");
        double len = (double) b->len, s, e;
        if (rel_index(vm, ARG(0), len, 0, &s) < 0 || rel_index(vm, ARG(1), len, len, &e) < 0) return -1;
        double n = e > s ? e - s : 0;
        jsv c, nv = jsv_from_num(n), r;
        if (species_ctor(vm, this_val, mk_obj(vm->ctor[JS_PROTO_ARRAY_BUFFER]), &c) < 0) return -1;
        if (js_construct(vm, c, 1, &nv, c, &r) < 0) return -1;
        js_array_buffer* nb = as_buffer(r);
        if (!nb) return lib_type_error(vm, "species constructor did not make an ArrayBuffer");
        if (nb->detached) return lib_type_error(vm, "new ArrayBuffer is detached");
        if (nb->immutable) return lib_type_error(vm, "new ArrayBuffer is immutable");
        if (nb == b) return lib_type_error(vm, "species constructor returned the same ArrayBuffer");
        if ((double) nb->len < n) return lib_type_error(vm, "new ArrayBuffer is too small");
        if (b->detached) return lib_type_error(vm, "ArrayBuffer is detached");
        uint64_t first = (uint64_t) s, cur = b->len;
        if (first < cur) {
            uint64_t cnt = (uint64_t) n < cur - first ? (uint64_t) n : cur - first;
            for (uint64_t i = 0; i < cnt; i++) nb->data[i] = b->data[first + i];
        }
        *out = r;
        return 0;
    }
    case T_AB_TRANSFER: case T_AB_TRANSFER_FIXED: case T_AB_TRANSFER_IMMUTABLE: {
        uint64_t n = b->len;
        if (ARG(0) != JSV_UNDEF && to_index(vm, ARG(0), &n) < 0) return -1;
        if (b->detached) return lib_type_error(vm, "ArrayBuffer is detached");
        if (b->immutable) return lib_type_error(vm, "ArrayBuffer is immutable");
        bool keep = id == T_AB_TRANSFER && b->resizable;
        uint64_t max = keep ? b->max_len : n;
        if (keep && n > max) return js_throw_error(vm, JS_ERR_RANGE, "new length exceeds maxByteLength");
        jsv r = new_buffer(vm, vm->proto[JS_PROTO_ARRAY_BUFFER], n, max, keep);
        if (r == JSV_UNDEF) return -1;
        js_array_buffer* nb = (js_array_buffer*) OBJ(r);
        uint64_t cnt = n < b->len ? n : b->len;
        for (uint64_t i = 0; i < cnt; i++) nb->data[i] = b->data[i];
        nb->immutable = id == T_AB_TRANSFER_IMMUTABLE;
        detach(vm, b);
        *out = r;
        return 0;
    }
    }
    return lib_type_error(vm, "unknown ArrayBuffer method");
}

// ---- Uint8Array base64 / hex ----

typedef struct {
    uint64_t read, written;
    bool err;
} codec_res;

static bool b64_space(uint16_t c) {
    return c == 9 || c == 10 || c == 12 || c == 13 || c == 32;
}

static int b64_value(uint16_t c, bool url) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == (url ? '-' : '+')) return 62;
    if (c == (url ? '_' : '/')) return 63;
    return -1;
}

// DecodeBase64Chunk: n sextets (2..4); false when extra bits must be zero and aren't
static bool b64_chunk(const int* q, int n, bool strict_bits, uint8_t* dst, uint64_t* w) {
    uint32_t v = (uint32_t) q[0] << 18 | (uint32_t) q[1] << 12 | (uint32_t) (n > 2 ? q[2] : 0) << 6 |
                 (uint32_t) (n > 3 ? q[3] : 0);
    uint8_t b[3] = {(uint8_t) (v >> 16), (uint8_t) (v >> 8), (uint8_t) v};
    int out = n - 1;
    if (strict_bits && out < 3 && b[out]) return false;
    for (int i = 0; i < out; i++) {
        if (dst) dst[*w] = b[i];
        (*w)++;
    }
    return true;
}

// FromBase64; lch: 0 loose, 1 strict, 2 stop-before-partial. dst may be NULL (count only).
static void from_b64(const uint16_t* s, uint64_t len, bool url, int lch, uint64_t max, uint8_t* dst, codec_res* r) {
    r->read = r->written = 0;
    r->err = false;
    if (max == 0) return;
    int q[4], n = 0;
    uint64_t i = 0;
    for (;;) {
        while (i < len && b64_space(s[i])) i++;
        if (i == len) {
            if (n > 0) {
                if (lch == 2) return;
                if (lch == 1 || n == 1) {
                    r->err = true;
                    return;
                }
                b64_chunk(q, n, false, dst, &r->written);
            }
            r->read = len;
            return;
        }
        uint16_t c = s[i++];
        if (c == '=') {
            if (n < 2) {
                r->err = true;
                return;
            }
            while (i < len && b64_space(s[i])) i++;
            if (n == 2) {
                if (i == len) {
                    if (lch != 2) r->err = true;
                    return;
                }
                if (s[i] == '=') {
                    i++;
                    while (i < len && b64_space(s[i])) i++;
                }
            }
            if (i < len || !b64_chunk(q, n, lch == 1, dst, &r->written)) {
                r->err = true;
                return;
            }
            r->read = len;
            return;
        }
        int v = b64_value(c, url);
        if (v < 0) {
            r->err = true;
            return;
        }
        uint64_t remaining = max - r->written;
        if ((remaining == 1 && n == 2) || (remaining == 2 && n == 3)) return;
        q[n++] = v;
        if (n == 4) {
            b64_chunk(q, 4, false, dst, &r->written);
            n = 0;
            r->read = i;
            if (r->written == max) return;
        }
    }
}

static int hex_digit(uint16_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void from_hex(const uint16_t* s, uint64_t len, uint64_t max, uint8_t* dst, codec_res* r) {
    r->read = r->written = 0;
    r->err = len & 1;
    while (!r->err && r->read < len && r->written < max) {
        int h = hex_digit(s[r->read]), l = hex_digit(s[r->read + 1]);
        if (h < 0 || l < 0) {
            r->err = true;
            break;
        }
        if (dst) dst[r->written] = (uint8_t) (h << 4 | l);
        r->written++;
        r->read += 2;
    }
}

// the options of fromBase64 / toBase64 / setFromBase64: alphabet, then lastChunkHandling or omitPadding
static int b64_options(js_vm* vm, jsv opt, bool encode, bool* url, int* lch_or_omit) {
    *url = false;
    *lch_or_omit = 0;
    if (opt == JSV_UNDEF) return 0;
    if (!jsv_is_obj(opt)) return lib_type_error(vm, "options must be an object");
    jsv v;
    if (js_get(vm, opt, lib_atom(vm, "alphabet"), opt, &v) < 0) return -1;
    if (v != JSV_UNDEF) {
        if (!jsv_is_str(v)) return lib_type_error(vm, "alphabet must be a string");
        if (js_str_eq(v, lib_str(vm, "base64url"))) *url = true;
        else if (!js_str_eq(v, lib_str(vm, "base64"))) return lib_type_error(vm, "invalid alphabet");
    }
    if (encode) {
        if (js_get(vm, opt, lib_atom(vm, "omitPadding"), opt, &v) < 0) return -1;
        *lch_or_omit = js_to_bool(v);
        return 0;
    }
    if (js_get(vm, opt, lib_atom(vm, "lastChunkHandling"), opt, &v) < 0) return -1;
    if (v != JSV_UNDEF) {
        if (!jsv_is_str(v)) return lib_type_error(vm, "lastChunkHandling must be a string");
        if (js_str_eq(v, lib_str(vm, "strict"))) *lch_or_omit = 1;
        else if (js_str_eq(v, lib_str(vm, "stop-before-partial"))) *lch_or_omit = 2;
        else if (!js_str_eq(v, lib_str(vm, "loose"))) return lib_type_error(vm, "invalid lastChunkHandling");
    }
    return 0;
}

static js_typed_array* as_u8(jsv v) {
    js_typed_array* t = as_view(v, JS_CLASS_TYPED_ARRAY);
    return t && t->kind == JS_TA_UINT8 ? t : 0;
}

static int u8_codec(js_vm* vm, uint32_t id, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    jsv a0 = ARG(0), a1 = ARG(1);
    bool url = false;
    int opt = 0;
    codec_res r;
    if (id == T_U8_FROM_B64 || id == T_U8_FROM_HEX) {
        if (!jsv_is_str(a0)) return lib_type_error(vm, "argument must be a string");
        if (id == T_U8_FROM_B64 && b64_options(vm, a1, false, &url, &opt) < 0) return -1;
        js_string* s = (js_string*) jsv_ptr(a0);
        if (id == T_U8_FROM_B64) from_b64(s->u, s->len, url, opt, (uint64_t) 1 << 53, 0, &r);
        else from_hex(s->u, s->len, (uint64_t) 1 << 53, 0, &r);
        if (r.err) return js_throw_error(vm, JS_ERR_SYNTAX, id == T_U8_FROM_B64 ? "invalid base64 string" : "invalid hex string");
        jsv ta = alloc_ta(vm, vm->proto[ta_ctor_proto(vm, JS_TA_UINT8)], JS_TA_UINT8, r.written);
        if (ta == JSV_UNDEF) return -1;
        s = (js_string*) jsv_ptr(a0);
        uint8_t* dst = r.written ? elem_ptr(OBJ(ta), 0) : 0;
        if (id == T_U8_FROM_B64) from_b64(s->u, s->len, url, opt, (uint64_t) 1 << 53, dst, &r);
        else from_hex(s->u, s->len, (uint64_t) 1 << 53, dst, &r);
        *out = ta;
        return 0;
    }
    js_typed_array* t = as_u8(this_val);
    if (!t) return lib_type_error(vm, "not a Uint8Array");
    if (id == T_U8_SET_B64 || id == T_U8_SET_HEX) {
        if (buf_of(t)->immutable) return lib_type_error(vm, "Uint8Array is backed by an immutable ArrayBuffer");
        if (!jsv_is_str(a0)) return lib_type_error(vm, "argument must be a string");
        if (id == T_U8_SET_B64 && b64_options(vm, a1, false, &url, &opt) < 0) return -1;
        if (view_oob(&t->o)) return lib_type_error(vm, "typed array is detached or out of bounds");
        uint64_t n = js_ta_length(&t->o);
        js_string* s = (js_string*) jsv_ptr(a0);
        uint8_t* dst = n ? elem_ptr(&t->o, 0) : 0;
        if (id == T_U8_SET_B64) from_b64(s->u, s->len, url, opt, n, dst, &r);
        else from_hex(s->u, s->len, n, dst, &r);
        if (r.err) return js_throw_error(vm, JS_ERR_SYNTAX, id == T_U8_SET_B64 ? "invalid base64 string" : "invalid hex string");
        jsv o = js_obj_plain(vm);
        if (o == JSV_UNDEF || lib_create_data(vm, o, lib_atom(vm, "read"), jsv_from_num((double) r.read)) < 0 ||
            lib_create_data(vm, o, lib_atom(vm, "written"), jsv_from_num((double) r.written)) < 0)
            return o == JSV_UNDEF ? lib_oom(vm) : -1;
        *out = o;
        return 0;
    }
    // toBase64 / toHex
    if (id == T_U8_TO_B64 && b64_options(vm, a0, true, &url, &opt) < 0) return -1;
    if (view_oob(&t->o)) return lib_type_error(vm, "typed array is detached or out of bounds");
    uint64_t n = js_ta_length(&t->o);
    uint64_t olen = id == T_U8_TO_HEX ? n * 2 : opt ? n / 3 * 4 + (n % 3 ? n % 3 + 1 : 0) : (n + 2) / 3 * 4;
    if (olen >= 0x40000000u) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
    uint16_t* buf = (uint16_t*) js_buf_alloc(vm, olen * 2 + 2);
    if (!buf) return lib_oom(vm);
    const uint8_t* p = n ? elem_ptr(&t->o, 0) : 0;
    uint64_t w = 0;
    if (id == T_U8_TO_HEX) {
        for (uint64_t i = 0; i < n; i++) {
            buf[w++] = (uint16_t) "0123456789abcdef"[p[i] >> 4];
            buf[w++] = (uint16_t) "0123456789abcdef"[p[i] & 15];
        }
    } else {
        const char* al = url ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
                             : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (uint64_t i = 0; i < n; i += 3) {
            uint32_t v = (uint32_t) p[i] << 16 | (i + 1 < n ? (uint32_t) p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
            int k = n - i >= 3 ? 4 : (int) (n - i) + 1;
            for (int j = 0; j < 4; j++) {
                if (j < k) buf[w++] = (uint16_t) al[(v >> (18 - 6 * j)) & 63];
                else if (!opt) buf[w++] = '=';
            }
        }
    }
    jsv str = js_str_from_u16(vm, buf, (uint32_t) w);
    js_buf_free(vm, buf);
    if (str == JSV_UNDEF) return lib_oom(vm);
    *out = str;
    return 0;
}

int js_lib_typed_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    uint32_t id = f->id;
    jsv a0 = ARG(0);
    if (id >= T_DV_GET && id < T_END) return dv_access(vm, id, this_val, argc, argv, out);
    if (id >= T_U8_FROM_B64 && id <= T_U8_SET_HEX) return u8_codec(vm, id, this_val, argc, argv, out);
    switch (id) {
    case T_ARRAY_BUFFER: {
        if (new_target == JSV_UNDEF) return lib_type_error(vm, "Constructor ArrayBuffer requires 'new'");
        uint64_t n, max = 0;
        bool resizable = false;
        if (to_index(vm, a0, &n) < 0) return -1;
        jsv opt = ARG(1);
        if (jsv_is_obj(opt)) {
            jsv m;
            if (js_get(vm, opt, lib_atom(vm, "maxByteLength"), opt, &m) < 0) return -1;
            if (m != JSV_UNDEF) {
                if (to_index(vm, m, &max) < 0) return -1;
                resizable = true;
                if (n > max) return js_throw_error(vm, JS_ERR_RANGE, "byteLength exceeds maxByteLength");
            }
        }
        js_object* proto;
        if (js_get_prototype_from_ctor(vm, new_target, JS_PROTO_ARRAY_BUFFER, &proto) < 0) return -1;
        *out = new_buffer(vm, proto, n, resizable ? max : n, resizable);
        return *out == JSV_UNDEF ? -1 : 0;
    }
    case T_AB_IS_VIEW:
        *out = jsv_bool(as_view(a0, JS_CLASS_TYPED_ARRAY) || as_view(a0, JS_CLASS_DATA_VIEW));
        return 0;
    case T_SPECIES: *out = this_val; return 0;
    case T_DETACH: {
        js_array_buffer* b = as_buffer(a0);
        if (!b) return lib_type_error(vm, "not an ArrayBuffer");
        if (b->immutable) return lib_type_error(vm, "an immutable ArrayBuffer can't be detached");
        detach(vm, b);
        return 0;
    }
    case T_AB_BYTE_LENGTH: case T_AB_MAX_BYTE_LENGTH: case T_AB_RESIZABLE: case T_AB_DETACHED: case T_AB_SLICE:
    case T_AB_RESIZE: case T_AB_TRANSFER: case T_AB_TRANSFER_FIXED: case T_AB_IMMUTABLE: case T_AB_TRANSFER_IMMUTABLE:
    case T_AB_SLICE_IMMUTABLE:
        return buffer_method(vm, id, this_val, argc, argv, out);
    case T_TYPED_ARRAY: return lib_type_error(vm, "Abstract class TypedArray not directly constructable");
    case T_TA_CTOR: return construct(vm, f->magic, argc, argv, new_target, out);
    case T_TA_FROM: case T_TA_OF: {
        jsv c = this_val;
        if (!js_is_constructor(c)) return lib_type_error(vm, "TypedArray.from / of: this is not a constructor");
        jsv list = js_array_new(vm, 0), mapfn = ARG(1), this_arg = ARG(2);
        if (list == JSV_UNDEF) return lib_oom(vm);
        if (id == T_TA_OF) {
            for (uint32_t i = 0; i < argc; i++)
                if (!js_array_push(vm, OBJ(list), argv[i])) return lib_oom(vm);
        } else {
            if (mapfn != JSV_UNDEF && !js_is_callable(mapfn)) return lib_type_error(vm, "mapping function is not callable");
            jsv m;
            if (js_get(vm, a0, vm->sym[JS_SYM_ITERATOR], a0, &m) < 0) return -1;
            if (!jsv_is_nullish(m)) {
                if (!js_is_callable(m)) return lib_type_error(vm, "Symbol.iterator is not a function");
                jsv iter, next, v;
                bool done;
                if (js_call(vm, m, a0, 0, 0, &iter) < 0) return -1;
                if (!jsv_is_obj(iter)) return lib_type_error(vm, "iterator is not an object");
                if (js_get(vm, iter, JS_A(vm, JS_ATOM_NEXT), iter, &next) < 0) return -1;
                for (;;) {
                    if (js_iter_step(vm, iter, next, &v, &done) < 0) return -1;
                    if (done) break;
                    if (!js_array_push(vm, OBJ(list), v)) return lib_oom(vm);
                }
            } else {
                jsv so;
                if (js_to_object(vm, a0, &so) < 0) return -1;
                list = so;
            }
        }
        double n;
        if (lib_length(vm, list, &n) < 0) return -1;
        jsv nv = jsv_from_num(n), r;
        if (ta_create(vm, c, 1, &nv, &r) < 0) return -1;
        for (double k = 0; k < n; k++) {
            jsv v;
            if (lib_get_index(vm, list, k, &v) < 0) return -1;
            if (id == T_TA_FROM && mapfn != JSV_UNDEF) {
                jsv args[2] = {v, jsv_from_num(k)};
                if (js_call(vm, mapfn, this_arg, 2, args, &v) < 0) return -1;
            }
            if (js_set(vm, r, jsv_from_num(k), v, r, true) < 0) return -1;
        }
        *out = r;
        return 0;
    }
    case T_BUFFER: case T_BYTE_LENGTH: case T_BYTE_OFFSET: case T_LENGTH: {
        js_typed_array* t = as_view(this_val, JS_CLASS_TYPED_ARRAY);
        if (!t) return lib_type_error(vm, "not a typed array");
        bool oob = view_oob(&t->o);
        if (id == T_BUFFER) *out = t->buffer;
        else if (id == T_BYTE_OFFSET) *out = jsv_from_num(oob ? 0 : (double) t->offset);
        else if (id == T_LENGTH) *out = jsv_from_num((double) js_ta_length(&t->o));
        else *out = jsv_from_num((double) (js_ta_length(&t->o) * g_esize[t->kind]));
        return 0;
    }
    case T_TO_STRING_TAG: {
        js_typed_array* t = as_view(this_val, JS_CLASS_TYPED_ARRAY);
        *out = t ? lib_str(vm, nth(g_names, t->kind)) : JSV_UNDEF;
        return 0;
    }
    case T_DATA_VIEW: {
        if (new_target == JSV_UNDEF) return lib_type_error(vm, "Constructor DataView requires 'new'");
        js_array_buffer* b = as_buffer(a0);
        if (!b) return lib_type_error(vm, "First argument to DataView constructor must be an ArrayBuffer");
        uint64_t off, n = 0;
        if (to_index(vm, ARG(1), &off) < 0) return -1;
        if (b->detached) return lib_type_error(vm, "ArrayBuffer is detached");
        if (off > b->len) return js_throw_error(vm, JS_ERR_RANGE, "Start offset is outside the bounds of the buffer");
        bool has_len = ARG(2) != JSV_UNDEF, track = false;
        if (!has_len) {
            if (b->resizable) track = true;
            else n = b->len - off;
        } else {
            if (to_index(vm, ARG(2), &n) < 0) return -1;
            if (off + n > b->len) return js_throw_error(vm, JS_ERR_RANGE, "Invalid DataView length");
        }
        js_object* proto;
        if (js_get_prototype_from_ctor(vm, new_target, JS_PROTO_DATA_VIEW, &proto) < 0) return -1;
        if (b->detached) return lib_type_error(vm, "ArrayBuffer is detached");
        if (off > b->len) return js_throw_error(vm, JS_ERR_RANGE, "Start offset is outside the bounds of the buffer");
        if (has_len && off + n > b->len) return js_throw_error(vm, JS_ERR_RANGE, "Invalid DataView length");
        *out = new_view(vm, proto, JS_CLASS_DATA_VIEW, JS_TA_UINT8, a0, off, n, track);
        return *out == JSV_UNDEF ? -1 : 0;
    }
    case T_DV_BUFFER: case T_DV_BYTE_LENGTH: case T_DV_BYTE_OFFSET: {
        js_typed_array* v = as_view(this_val, JS_CLASS_DATA_VIEW);
        if (!v) return lib_type_error(vm, "not a DataView");
        if (id == T_DV_BUFFER) {
            *out = v->buffer;
            return 0;
        }
        // IsViewOutOfBounds: +0
        *out = jsv_from_num(view_oob(&v->o) ? 0 : (double) (id == T_DV_BYTE_OFFSET ? v->offset : js_ta_length(&v->o)));
        return 0;
    }
    }
    return proto_method(vm, id, this_val, argc, argv, out);
}

bool js_lib_typed_host_init(js_vm* vm, js_object* target) {
    return lib_fn(vm, target, "detachArrayBuffer", T_DETACH, 1) != JSV_UNDEF;
}

#define FN(target, name, id, len) \
    if (lib_fn(vm, target, name, id, len) == JSV_UNDEF) return false

static bool getter(js_vm* vm, js_object* o, const char* name, uint32_t id) {
    char gn[48] = "get ";
    uint32_t i = 0;
    while (name[i] && i < 40) {
        gn[4 + i] = name[i];
        i++;
    }
    return lib_getter(vm, o, lib_atom(vm, name), gn, id);
}

#define GETTER(o, name, id) \
    if (!getter(vm, o, name, id)) return false

bool js_lib_typed_init(js_vm* vm) {
    uint32_t wc = JS_P_WRITABLE | JS_P_CONFIGURABLE;
    // ArrayBuffer
    js_object* abp = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    if (!abp) return false;
    vm->proto[JS_PROTO_ARRAY_BUFFER] = abp;
    js_object* abc = lib_ctor(vm, "ArrayBuffer", T_ARRAY_BUFFER, 1, JS_PROTO_ARRAY_BUFFER);
    if (!abc) return false;
    FN(abc, "isView", T_AB_IS_VIEW, 1);
    if (!lib_getter(vm, abc, vm->sym[JS_SYM_SPECIES], "get [Symbol.species]", T_SPECIES)) return false;
    GETTER(abp, "byteLength", T_AB_BYTE_LENGTH);
    GETTER(abp, "maxByteLength", T_AB_MAX_BYTE_LENGTH);
    GETTER(abp, "resizable", T_AB_RESIZABLE);
    GETTER(abp, "detached", T_AB_DETACHED);
    GETTER(abp, "immutable", T_AB_IMMUTABLE);
    FN(abp, "slice", T_AB_SLICE, 2);
    FN(abp, "resize", T_AB_RESIZE, 1);
    FN(abp, "transfer", T_AB_TRANSFER, 0);
    FN(abp, "transferToFixedLength", T_AB_TRANSFER_FIXED, 0);
    FN(abp, "transferToImmutable", T_AB_TRANSFER_IMMUTABLE, 0);
    FN(abp, "sliceToImmutable", T_AB_SLICE_IMMUTABLE, 2);
    if (!js_define_value(vm, abp, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "ArrayBuffer"), JS_P_CONFIGURABLE)) return false;

    // %TypedArray%
    js_object* tap = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    if (!tap) return false;
    vm->proto[JS_PROTO_TYPED_ARRAY] = tap;
    jsv tcv = js_native_new(vm, T_TYPED_ARRAY, 0, "TypedArray", 0);
    if (tcv == JSV_UNDEF) return false;
    js_object* tc = OBJ(tcv);
    tc->h.aux |= JS_O_CONSTRUCTOR;
    if (!js_define_value(vm, tc, JS_A(vm, JS_ATOM_PROTOTYPE), mk_obj(tap), 0) ||
        !js_define_value(vm, tap, JS_A(vm, JS_ATOM_CONSTRUCTOR), tcv, wc))
        return false;
    FN(tc, "from", T_TA_FROM, 1);
    FN(tc, "of", T_TA_OF, 0);
    if (!lib_getter(vm, tc, vm->sym[JS_SYM_SPECIES], "get [Symbol.species]", T_SPECIES)) return false;
    GETTER(tap, "buffer", T_BUFFER);
    GETTER(tap, "byteLength", T_BYTE_LENGTH);
    GETTER(tap, "byteOffset", T_BYTE_OFFSET);
    GETTER(tap, "length", T_LENGTH);
    if (!lib_getter(vm, tap, vm->sym[JS_SYM_TO_STRING_TAG], "get [Symbol.toStringTag]", T_TO_STRING_TAG)) return false;
    static const char methods[] = "at\0copyWithin\0entries\0every\0fill\0filter\0find\0findIndex\0findLast\0findLastIndex\0"
                                  "forEach\0includes\0indexOf\0join\0keys\0lastIndexOf\0map\0reduce\0reduceRight\0"
                                  "reverse\0set\0slice\0some\0sort\0subarray\0toLocaleString\0toReversed\0toSorted\0"
                                  "values\0with";
    static const uint8_t lens[] = {1, 2, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 1, 1, 1, 0, 1, 2, 1, 1, 2, 0, 0, 1, 0, 2};
    const char* m = methods;
    jsv values = JSV_UNDEF;
    for (uint32_t i = 0; i <= T_WITH - T_AT; i++) {
        jsv fv = lib_fn(vm, tap, m, T_AT + i, lens[i]);
        if (fv == JSV_UNDEF) return false;
        if (T_AT + i == T_VALUES) values = fv;
        while (*m) m++;
        m++;
    }
    jsv ats;
    if (js_get(vm, mk_obj(vm->proto[JS_PROTO_ARRAY]), JS_A(vm, JS_ATOM_TO_STRING), mk_obj(vm->proto[JS_PROTO_ARRAY]), &ats) < 0 ||
        !js_define_value(vm, tap, JS_A(vm, JS_ATOM_TO_STRING), ats, wc) ||
        !js_define_value(vm, tap, vm->sym[JS_SYM_ITERATOR], values, wc))
        return false;

    // Int8Array .. Float64Array
    for (uint32_t k = 0; k < JS_TA_COUNT; k++) {
        js_object* p = js_obj_new(vm, tap, JS_CLASS_OBJECT, sizeof(js_object));
        if (!p) return false;
        int slot = ta_ctor_proto(vm, k);
        vm->proto[slot] = p;
        js_object* c = lib_ctor(vm, nth(g_names, k), T_TA_CTOR, 3, slot);
        if (!c) return false;
        ((js_native*) c)->magic = (uint16_t) k;
        c->proto = tc;
        jsv bpe = jsv_from_num(g_esize[k]);
        if (!lib_val(vm, c, "BYTES_PER_ELEMENT", bpe, 0) || !lib_val(vm, p, "BYTES_PER_ELEMENT", bpe, 0)) return false;
        if (k == JS_TA_UINT8) {
            FN(c, "fromBase64", T_U8_FROM_B64, 1);
            FN(c, "fromHex", T_U8_FROM_HEX, 1);
            FN(p, "toBase64", T_U8_TO_B64, 0);
            FN(p, "toHex", T_U8_TO_HEX, 0);
            FN(p, "setFromBase64", T_U8_SET_B64, 1);
            FN(p, "setFromHex", T_U8_SET_HEX, 1);
        }
    }

    // DataView
    js_object* dvp = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    if (!dvp) return false;
    vm->proto[JS_PROTO_DATA_VIEW] = dvp;
    if (!lib_ctor(vm, "DataView", T_DATA_VIEW, 1, JS_PROTO_DATA_VIEW)) return false;
    GETTER(dvp, "buffer", T_DV_BUFFER);
    GETTER(dvp, "byteLength", T_DV_BYTE_LENGTH);
    GETTER(dvp, "byteOffset", T_DV_BYTE_OFFSET);
    for (uint32_t k = 0; k < JS_TA_COUNT; k++) {
        if (k == JS_TA_UINT8C) continue;
        char name[16] = "get";
        const char* t = nth(g_dv, k);
        uint32_t i = 0;
        while (t[i]) {
            name[3 + i] = t[i];
            i++;
        }
        FN(dvp, name, T_DV_GET + k, 1);
        name[0] = 's';
        FN(dvp, name, T_DV_SET + k, 2);
    }
    return js_define_value(vm, dvp, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "DataView"), JS_P_CONFIGURABLE);
}
