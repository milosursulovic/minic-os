#pragma once
// Bytecode: a byte opcode, then its operands (little-endian u8/u16/u32).
// Stack effects in the comments; jump targets are absolute.

enum js_op {
    OP_NOP,
    OP_UNDEF, OP_NULL, OP_TRUE, OP_FALSE, OP_HOLE,   // -> v
    OP_CONST,        // u32 const -> v
    OP_INT,          // i32 -> number
    OP_THIS,         // -> this
    OP_CALLEE,       // -> the running function
    OP_NEW_TARGET,   // -> new.target
    OP_POP,          // v ->
    OP_DUP,          // a -> a a
    OP_DUP2,         // a b -> a b a b
    OP_SWAP,         // a b -> b a
    OP_ROT3,         // a b c -> c a b
    OP_ROT4,         // a b c d -> d a b c
    OP_OVER,         // a b -> a b a
    // locals
    OP_GET_LOC,      // u32 slot -> v
    OP_PUT_LOC,      // u32 slot: v ->
    OP_SET_LOC,      // u32 slot: v -> v
    OP_GET_LOC_CHK,  // u32 slot, u32 name: -> v (ReferenceError before initialization)
    OP_SET_LOC_CHK,  // u32 slot, u32 name: v -> v
    // environments
    OP_GET_ENV,      // u16 hops, u32 slot -> v
    OP_PUT_ENV,      // u16 hops, u32 slot: v ->
    OP_SET_ENV,      // u16 hops, u32 slot: v -> v
    OP_GET_ENV_CHK,  // u16 hops, u32 slot, u32 name -> v
    OP_SET_ENV_CHK,  // u16 hops, u32 slot, u32 name: v -> v
    // names (dynamic: with, eval, globals)
    OP_GET_NAME,     // u32 name -> v
    OP_GET_NAME_CALL,// u32 name -> f this
    OP_SET_NAME,     // u32 name: v -> v
    OP_INIT_NAME,    // u32 name: v -> (initializes a lexical binding found by name)
    OP_TYPEOF_NAME,  // u32 name -> string
    OP_DELETE_NAME,  // u32 name -> bool
    OP_DECL_VAR,     // u32 name (global / eval var: created if missing)
    OP_DECL_FUNC,    // u32 name: f -> (global / eval function declaration)
    OP_DECL_LEX,     // u32 name, u8 const: (global / eval lexical binding, uninitialized)
    OP_DECL_ANNEXB,  // u32 name -> bool (B.3.2.2 / B.3.2.3: a var for a block function, if it may have one)
    OP_SET_VAR,      // u32 name: v -> (the variable environment's binding, past any block binding)
    // properties
    OP_GET_FIELD,    // u32 name: o -> v
    OP_GET_FIELD_KEEP, // u32 name: o -> o v
    OP_SET_FIELD,    // u32 name: o v -> v
    OP_GET_ELEM,     // o k -> v
    OP_GET_ELEM_KEEP,// o k -> o v
    OP_SET_ELEM,     // o k v -> v
    OP_DELETE_FIELD, // u32 name: o -> bool
    OP_DELETE_ELEM,  // o k -> bool
    OP_TO_KEY,       // o k -> o key (RequireObjectCoercible(o), ToPropertyKey(k))
    OP_TO_NUMERIC,   // v -> n
    OP_TO_STRING,    // v -> string
    // operators
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_EXP,
    OP_SHL, OP_SAR, OP_SHR, OP_BAND, OP_BOR, OP_BXOR,
    OP_EQ, OP_NE, OP_SEQ, OP_SNE, OP_LT, OP_GT, OP_LE, OP_GE, OP_IN, OP_INSTANCEOF,
    OP_NEG, OP_PLUS, OP_NOT, OP_BNOT, OP_TYPEOF, OP_INC, OP_DEC,
    // control
    OP_JMP,          // u32 target
    OP_JF,           // u32: v ->
    OP_JT,           // u32: v ->
    OP_JF_KEEP,      // u32: v -> v (jumps keeping v) | -> (falls through)
    OP_JT_KEEP,      // u32
    OP_JNN_KEEP,     // u32: jumps keeping v when v is not null/undefined
    OP_JNULLISH,     // u32: v -> v (jumps keeping v when nullish)
    OP_JNULLISH_AT,  // u8 k, u32: jumps when the value k below the top is nullish (the stack kept)
    OP_CALL,         // u16 argc: f this args... -> r
    OP_CALL_EVAL,    // u16 argc: f this args... -> r (direct eval if f is %eval%)
    OP_NEW,          // u16 argc: f args... -> r
    OP_RET,          // v ->
    OP_RET_UNDEF,
    OP_THROW,        // v ->
    OP_THROW_REF,    // u32 name (ReferenceError: not defined)
    OP_THROW_CONST,  // u32 name (TypeError: assignment to constant)
    OP_THROW_TYPE,   // u32 message const
    // creating things
    OP_CLOSURE,      // u32 code const -> f
    OP_OBJECT,       // -> o
    OP_ARRAY,        // -> a
    OP_DEF_FIELD,    // u32 name: o v -> o
    OP_DEF_ELEM,     // o k v -> o
    OP_DEF_GETTER,   // o k f -> o
    OP_DEF_SETTER,   // o k f -> o
    OP_SET_PROTO,    // o v -> o (__proto__: v in an object literal)
    OP_APPEND,       // a v -> a
    OP_APPEND_HOLE,  // a -> a
    OP_SET_NAME_FN,  // u32 name: f -> f (SetFunctionName for anonymous functions)
    OP_SET_NAME_FN_KEY, // k f -> k f
    OP_REGEXP,       // u32 pattern, u32 flags -> r
    OP_ARGUMENTS,    // u32 n, then n x u32 (env slot + 1 each parameter index aliases, 0 none);
                     // n = 0xFFFFFFFF: unmapped, no list -> the arguments object
    // scopes
    OP_PUSH_ENV,     // u32 names const, u32 size
    OP_POP_ENV,
    OP_COPY_ENV,     // per-iteration copy of the innermost environment
    OP_WITH,         // o -> (pushes an object environment)
    OP_TRY,          // u32 handler
    OP_TRY_END,
    OP_END_FINALLY,  // value kind -> (0 normal, 1 throw value, 2 jump to value)
    OP_FOR_IN,       // o -> iterator
    OP_FOR_IN_NEXT,  // u32 local (the iterator), u32 exit: -> key | (jumps when done)
    // iteration: a record in two locals (iterator, undefined once done; next)
    OP_GET_ITER,     // v -> iter next
    OP_ITER_STEP,    // u32 it, u32 nx, u32 exit: -> value (jumps when done)
    OP_ITER_VALUE,   // u32 it, u32 nx: -> value (undefined once done)
    OP_ITER_REST,    // u32 it, u32 nx: -> an array of the rest
    OP_ITER_CLOSE,   // u32 it (IteratorClose, normal completion)
    OP_ITER_CLOSE_THROW, // u32 it (the pending exception kept, errors ignored)
    OP_SPREAD,       // a v -> a (the iterable's values appended)
    OP_CALL_SPREAD,  // u8 eval: f this arr -> r
    OP_NEW_SPREAD,   // f arr -> r
    OP_JNUNDEF_KEEP, // u32: jumps keeping v when v is not undefined, else drops it
    OP_REQ_COERCIBLE,// v -> v (TypeError for null / undefined)
    OP_TO_PROPKEY,   // k -> key
    OP_OBJ_REST,     // src ex -> o (the own enumerable properties not in the array ex)
    OP_COPY_DATA,    // o src -> o ({...src})
    OP_REST,         // u32 from -> an array of the arguments from there
    // classes
    OP_CLASS,        // u32 code, u8 heritage: [superclass] -> F proto
    OP_CLASS_METHOD, // u8 kind (0 method, 1 getter, 2 setter): home key fn ->
    OP_CLASS_ADD,    // u8 kind: list home key fn -> (an element record for later)
    OP_CLASS_FIELDS, // F list -> F (the instance elements)
    OP_INIT_ELEMENTS,// target list -> (runs element records on target)
    OP_RUN_FIELDS,   // F obj -> (F's instance elements on obj)
    OP_NEW_PRIVATE,  // u32 description -> a new private name
    OP_GET_PRIVATE,  // o sym -> v
    OP_GET_PRIVATE_KEEP, // o sym -> o v
    OP_SET_PRIVATE,  // o sym v -> v
    OP_HAS_PRIVATE,  // sym o -> bool
    OP_GET_SUPER,    // this key -> v
    OP_GET_SUPER_KEEP, // this key -> this v
    OP_SET_SUPER,    // this key v -> v
    OP_SUPER_CALL,   // u16 argc: F new.target args... -> the new this
    OP_SUPER_CALL_SPREAD, // F new.target arr -> the new this
    OP_THROW_IF_INIT,// v -> (ReferenceError unless v is the TDZ marker: super() twice)
    OP_SET_HOME,     // u8 n: home (n values) f -> the same, f's home object set
    // generators
    OP_GEN_START,    // the generator object returned, the frame suspended (resumed with: received mode)
    OP_YIELD,        // v -> (suspends; resumed with: received mode)
    OP_YIELD_RAW,    // inner result -> (yield*: next() returns it as it is)
    OP_GEN_RESUME,   // u32 return path: received mode -> received (throws for mode 1, jumps for 2)
    OP_DELEGATE,     // u32 it, nx, done, ret: received mode -> inner result | value (jumps when done)
    // explicit resource management: the list in a local, DisposeResources at a finally
    OP_USING_INIT,   // u32 local: a new resource list there
    OP_USING_ADD,    // u32 local, u8 hint (0 using, 1 await using): v -> v
    OP_DISPOSE_BEGIN,// u32 err: value kind -> value kind (err: the thrown value, or the hole)
    OP_DISPOSE_STEP, // u32 list, u32 err, u32 done: -> an awaitable | (jumps when done)
    OP_DISPOSE_AWAITED, // u32 err: value mode -> (a rejection combined into err)
    OP_DISPOSE_FINISH,  // u32 err: value kind -> value' kind' (an error replaces the completion)
    // modules
    OP_GET_IMPORT,   // u16 hops (to the module's environment), u32 import slot, u32 name -> v
    OP_IMPORT_META,  // u16 hops -> import.meta
    OP_IMPORT_CALL,  // u16 hops (0xFFFF: a script): specifier options -> promise
    OP_ASYNC_START,  // an async function's first instruction: its promise
    OP_AWAIT,        // v -> (suspends, the caller gets the promise; resumed with: value mode)
    // for await
    OP_GET_ASYNC_ITER, // v -> iter next
    OP_ITER_RESULT,  // u32 exit: r -> value | (jumps when done)
    OP_ITER_RETURN,  // u32 it, u32 skip: -> return()'s result | (jumps when none), the iterator marked done
    OP_CHECK_OBJ,    // r -> (TypeError unless an object)
    // yield* in an async generator: the received completion in two locals (value, mode)
    OP_ADELEGATE,    // u32 it, nx, rv, rm, no-return, no-throw: -> the inner call's result | (jumps)
    OP_ADELEGATE_RES,// u32 rm, done, ret: r -> value (jumps when done: to ret for a return)
    OP_JMODE,        // u32 rm, target: jumps unless the received mode is return
    OP_UNWRAP,       // u32 rv, rm: value mode -> (an awaited return value: a return, or a throw)
    OP_DEBUGGER,
    // a reference to a name resolved before the right-hand side runs (with, eval, globals)
    OP_REF_NAME,     // u32 name -> base aux
    OP_GET_REF,      // u32 name: base aux -> base aux v
    OP_PUT_REF,      // u32 name: base aux v -> v
    // a super property reference for assignment: its base is found before the
    // right-hand side runs, its key converted when the reference is used
    OP_SUPER_REF,    // u8 convert: this k -> this k base (convert: k to a property key after base)
    OP_GET_SUPER_REF,// this key base -> this key base v
    OP_SET_SUPER_REF,// this k base v -> v
    OP_ROT5,         // a b c d e -> e a b c d
    OP_GLOBAL_CHECK, // u32 name, u8 kind: a script's GlobalDeclarationInstantiation checks, before any binding
    OP_THIS_RET,     // u32 name: this -> this (a derived constructor's return: ReferenceError, in the caller's realm, before super())
    OP_COUNT
};
