// The JavaScript heap: cells of size classes carved from 64KB pages,
// pages from a few big superchunks (html_pages_alloc - a process has only
// 256 mappings, so superchunks grow geometrically), mark-sweep collection.
//
// Roots: the VM's stacks, frames and realm, plus the C stack scanned
// conservatively (any word that points into a live cell, or is a NaN-boxed
// value pointing into one, keeps it). Cells never move.

#include "js_rt.h"

#define PAGE_SHIFT 16
#define PAGE_SIZE (1u << PAGE_SHIFT)
#define NCLASSES 56
#define SMALL_MAX (32u << 10)    // cells up to this size share pages; bigger ones get their own pages
#define SUPER_MIN (1u << 20)
#define SUPER_MAX (16u << 20)

enum { PG_FREE, PG_SMALL, PG_LARGE, PG_TAIL };

typedef struct {
    uint8_t kind;
    uint8_t cls;
    uint16_t pad;
    uint32_t head;   // PG_TAIL: page index of the large cell's head; PG_LARGE: page count
} js_page;

struct js_chunk {           // a superchunk
    uint8_t* base;          // page aligned
    uint8_t* raw;           // as allocated
    uint64_t raw_size;
    uint32_t npages;
    uint32_t free_pages;
    js_page pages[];
};

static const uint32_t g_class_size_unused = 0;

static uint32_t class_size(uint32_t c) {
    if (c < 16) return (c + 1) * 16;
    c -= 16;
    uint32_t base = 256u << (c / 4);
    return base + (base / 4) * (c % 4) + base / 4;  // 320, 384, 448, 512, 640 ...
}

static uint32_t size_class(uint64_t size) {
    if (size <= 256) return size == 0 ? 0 : (uint32_t) ((size - 1) / 16);
    uint32_t c = 16;
    while (class_size(c) < size) c++;
    return c;
}

typedef struct free_cell {
    js_cell h;
    struct free_cell* next;
} free_cell;

bool js_mem_init(js_vm* vm) {
    (void) g_class_size_unused;
    vm->gc_threshold = 4u << 20;
    return true;
}

void js_mem_free(js_vm* vm) {
    for (uint32_t i = 0; i < vm->nchunks; i++) {
        html_pages_free(vm->chunks[i]->raw, vm->chunks[i]->raw_size);
    }
    if (vm->chunks) html_pages_free(vm->chunks, (uint64_t) vm->chunk_cap * sizeof(js_chunk*));
    if (vm->mark_stack) html_pages_free(vm->mark_stack, (uint64_t) vm->mark_cap * sizeof(void*));
    vm->chunks = 0;
    vm->nchunks = 0;
}

static js_chunk* new_super(js_vm* vm, uint64_t min_bytes) {
    uint64_t want = SUPER_MIN;
    for (uint32_t i = 0; i < vm->nchunks && want < SUPER_MAX; i++) want *= 2;
    if (want < min_bytes) want = min_bytes;
    uint32_t npages = (uint32_t) ((want + PAGE_SIZE - 1) >> PAGE_SHIFT);
    uint64_t meta = sizeof(js_chunk) + (uint64_t) npages * sizeof(js_page);
    uint64_t raw_size = (uint64_t) npages * PAGE_SIZE + PAGE_SIZE + meta;
    if (vm->nchunks == vm->chunk_cap) {
        uint32_t cap = vm->chunk_cap ? vm->chunk_cap * 2 : 16;
        js_chunk** n = (js_chunk**) html_pages_alloc((uint64_t) cap * sizeof(js_chunk*));
        if (!n) return 0;
        for (uint32_t i = 0; i < vm->nchunks; i++) n[i] = vm->chunks[i];
        if (vm->chunks) html_pages_free(vm->chunks, (uint64_t) vm->chunk_cap * sizeof(js_chunk*));
        vm->chunks = n;
        vm->chunk_cap = cap;
    }
    uint8_t* raw = (uint8_t*) html_pages_alloc(raw_size);
    if (!raw) return 0;
    js_chunk* c = (js_chunk*) raw;
    uintptr_t b = ((uintptr_t) raw + meta + PAGE_SIZE - 1) & ~(uintptr_t) (PAGE_SIZE - 1);
    c->base = (uint8_t*) b;
    c->raw = raw;
    c->raw_size = raw_size;
    c->npages = npages;
    c->free_pages = npages;
    // keep sorted by base
    uint32_t i = vm->nchunks;
    while (i > 0 && vm->chunks[i - 1]->base > c->base) {
        vm->chunks[i] = vm->chunks[i - 1];
        i--;
    }
    vm->chunks[i] = c;
    vm->nchunks++;
    vm->heap_bytes += (uint64_t) npages * PAGE_SIZE;
    return c;
}

// n contiguous free pages: returns the chunk and the first page.
static js_chunk* take_pages(js_vm* vm, uint32_t n, uint32_t* first) {
    for (int attempt = 0; attempt < 2; attempt++) {
        for (uint32_t k = 0; k < vm->nchunks; k++) {
            js_chunk* c = vm->chunks[k];
            if (c->free_pages < n) continue;
            uint32_t run = 0;
            for (uint32_t i = 0; i < c->npages; i++) {
                run = c->pages[i].kind == PG_FREE ? run + 1 : 0;
                if (run == n) {
                    *first = i + 1 - n;
                    c->free_pages -= n;
                    return c;
                }
            }
        }
        if (!new_super(vm, (uint64_t) n * PAGE_SIZE)) return 0;
    }
    return 0;
}

static void* alloc_raw(js_vm* vm, uint64_t size) {
    if (size > SMALL_MAX) {
        uint32_t n = (uint32_t) ((size + PAGE_SIZE - 1) >> PAGE_SHIFT);
        uint32_t first;
        js_chunk* c = take_pages(vm, n, &first);
        if (!c) return 0;
        c->pages[first].kind = PG_LARGE;
        c->pages[first].head = n;
        for (uint32_t i = 1; i < n; i++) {
            c->pages[first + i].kind = PG_TAIL;
            c->pages[first + i].head = first;
        }
        uint8_t* p = c->base + ((uint64_t) first << PAGE_SHIFT);
        for (uint64_t i = 0; i < size; i += 8) *(uint64_t*) (p + i) = 0;
        return p;
    }
    uint32_t cls = size_class(size);
    free_cell* f = (free_cell*) vm->free_lists[cls];
    if (!f) {
        uint32_t cs = class_size(cls);
        uint32_t npg = cs <= 4096 ? 1 : (uint32_t) (((uint64_t) cs * 8 + PAGE_SIZE - 1) / PAGE_SIZE);  // >= 8 cells
        uint32_t first;
        js_chunk* c = take_pages(vm, npg, &first);
        if (!c) return 0;
        for (uint32_t i = 0; i < npg; i++) {
            c->pages[first + i].kind = i == 0 ? PG_SMALL : PG_TAIL;
            c->pages[first + i].cls = (uint8_t) cls;
            c->pages[first + i].head = i == 0 ? npg : first;
        }
        uint8_t* p = c->base + ((uint64_t) first << PAGE_SHIFT);
        uint64_t bytes = (uint64_t) npg << PAGE_SHIFT;
        uint32_t count = (uint32_t) (bytes / cs);
        for (uint32_t i = count; i-- > 0;) {
            free_cell* cell = (free_cell*) (p + (uint64_t) i * cs);
            cell->h.type = JS_CELL_FREE;
            cell->next = f;
            f = cell;
        }
    }
    vm->free_lists[cls] = f->next;
    uint32_t cs = class_size(cls);
    uint64_t* w = (uint64_t*) f;
    for (uint32_t i = 0; i < (size + 7) / 8 && i < cs / 8; i++) w[i] = 0;
    return f;
}

static uint64_t cell_size(js_vm* vm, void* p);

void* js_cell_alloc(js_vm* vm, uint32_t type, uint64_t size) {
    if (size < sizeof(js_cell) + 8) size = sizeof(js_cell) + 8;
    // an allocation (and its share of collecting) costs about as much as a few
    // instructions: counted against the step limit, so code that allocates in
    // natives (promise jobs, say) is bounded like code that doesn't
    vm->steps += 2 + (size >> 7);
    if (vm->allocated > vm->gc_threshold && !vm->gc_running) js_gc(vm);
    js_cell* c = (js_cell*) alloc_raw(vm, size);
    if (!c) {
        js_gc(vm);
        c = (js_cell*) alloc_raw(vm, size);
        if (!c) {
            vm->out_of_memory = true;
            return 0;
        }
    }
    c->type = (uint8_t) type;
    vm->allocated += size;
    return c;
}

void* js_buf_alloc(js_vm* vm, uint64_t size) {
    js_cell* c = (js_cell*) js_cell_alloc(vm, JS_CELL_BUF, size + sizeof(js_cell) + 8);
    if (!c) return 0;
    c->aux = 0;
    ((uint64_t*) c)[1] = size;
    return (uint8_t*) c + 16;
}

void js_buf_free(js_vm* vm, void* p) {
    if (!p) return;
    js_cell* c = (js_cell*) ((uint8_t*) p - 16);
    uint64_t size = cell_size(vm, c);
    if (size > SMALL_MAX) {
        // release the pages
        for (uint32_t k = 0; k < vm->nchunks; k++) {
            js_chunk* ch = vm->chunks[k];
            if ((uint8_t*) c >= ch->base && (uint8_t*) c < ch->base + ((uint64_t) ch->npages << PAGE_SHIFT)) {
                uint32_t pg = (uint32_t) (((uint8_t*) c - ch->base) >> PAGE_SHIFT);
                uint32_t n = ch->pages[pg].head;
                for (uint32_t i = 0; i < n; i++) ch->pages[pg + i].kind = PG_FREE;
                ch->free_pages += n;
                break;
            }
        }
        return;
    }
    free_cell* f = (free_cell*) c;
    f->h.type = JS_CELL_FREE;
    uint32_t cls = size_class(size);
    f->next = (free_cell*) vm->free_lists[cls];
    vm->free_lists[cls] = f;
}

void* js_buf_realloc(js_vm* vm, void* p, uint64_t size) {
    if (!p) return js_buf_alloc(vm, size);
    uint64_t old = ((uint64_t*) ((uint8_t*) p - 16))[1];
    if (size <= old) {
        ((uint64_t*) ((uint8_t*) p - 16))[1] = size;  // shrink in place
        return p;
    }
    uint64_t room = cell_size(vm, (uint8_t*) p - 16) - 16;
    if (size <= room) {
        uint8_t* b = (uint8_t*) p;
        for (uint64_t i = old; i < size; i++) b[i] = 0;
        ((uint64_t*) (b - 16))[1] = size;
        return p;
    }
    uint8_t* n = (uint8_t*) js_buf_alloc(vm, size);
    if (!n) return 0;
    uint64_t* d = (uint64_t*) n;
    const uint64_t* s = (const uint64_t*) p;
    for (uint64_t i = 0; i < old / 8; i++) d[i] = s[i];
    for (uint64_t i = old & ~7ull; i < old; i++) n[i] = ((const uint8_t*) p)[i];
    js_buf_free(vm, p);
    return n;
}

// ---- finding cells ----

static js_chunk* chunk_of(js_vm* vm, uintptr_t p) {
    uint32_t lo = 0, hi = vm->nchunks;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        js_chunk* c = vm->chunks[mid];
        if (p < (uintptr_t) c->base) hi = mid;
        else if (p >= (uintptr_t) c->base + ((uint64_t) c->npages << PAGE_SHIFT)) lo = mid + 1;
        else return c;
    }
    return 0;
}

// The cell containing p (any interior address), or NULL.
static js_cell* cell_at(js_vm* vm, uintptr_t p) {
    js_chunk* c = chunk_of(vm, p);
    if (!c) return 0;
    uint32_t pg = (uint32_t) ((p - (uintptr_t) c->base) >> PAGE_SHIFT);
    js_page* d = &c->pages[pg];
    if (d->kind == PG_FREE) return 0;
    if (d->kind == PG_TAIL) {
        pg = d->head;
        d = &c->pages[pg];
    }
    uint8_t* start = c->base + ((uint64_t) pg << PAGE_SHIFT);
    if (d->kind == PG_LARGE) return (js_cell*) start;
    uint32_t cs = class_size(d->cls);
    uint64_t off = p - (uintptr_t) start;
    uint64_t idx = off / cs;
    if ((idx + 1) * cs > ((uint64_t) d->head << PAGE_SHIFT)) return 0;  // the run's unused tail
    return (js_cell*) (start + idx * cs);
}

static uint64_t cell_size(js_vm* vm, void* p) {
    js_chunk* c = chunk_of(vm, (uintptr_t) p);
    uint32_t pg = (uint32_t) (((uintptr_t) p - (uintptr_t) c->base) >> PAGE_SHIFT);
    js_page* d = &c->pages[pg];
    if (d->kind == PG_LARGE) return (uint64_t) d->head << PAGE_SHIFT;
    if (d->kind == PG_TAIL && c->pages[d->head].kind == PG_LARGE) return (uint64_t) c->pages[d->head].head << PAGE_SHIFT;
    return class_size(d->cls);
}

// ---- marking ----

static void push_mark(js_vm* vm, js_cell* c) {
    if (!c || c->mark || c->type < JS_CELL_STRING) return;
    c->mark = 1;
    if (c->type == JS_CELL_STRING) return;  // nothing inside
    if (vm->mark_len == vm->mark_cap) {
        uint32_t cap = vm->mark_cap ? vm->mark_cap * 2 : 4096;
        void** n = (void**) html_pages_alloc((uint64_t) cap * sizeof(void*));
        if (!n) {
            vm->mark_overflow = true;  // found again by a heap scan
            return;
        }
        void** o = (void**) vm->mark_stack;
        for (uint32_t i = 0; i < vm->mark_len; i++) n[i] = o[i];
        if (o) html_pages_free(o, (uint64_t) vm->mark_cap * sizeof(void*));
        vm->mark_stack = n;
        vm->mark_cap = cap;
    }
    ((void**) vm->mark_stack)[vm->mark_len++] = c;
}

static void mark_v(js_vm* vm, jsv v) {
    uint64_t t = jsv_tag(v);
    if (t == JSV_TAG_STR || t == JSV_TAG_OBJ || t == JSV_TAG_SYM || t == JSV_TAG_BIG) push_mark(vm, (js_cell*) jsv_ptr(v));
}

static void mark_vs(js_vm* vm, const jsv* v, uint64_t n) {
    for (uint64_t i = 0; i < n; i++) mark_v(vm, v[i]);
}

static void trace(js_vm* vm, js_cell* c) {
    switch (c->type) {
    case JS_CELL_SYMBOL: mark_v(vm, ((js_symbol*) c)->desc); break;
    case JS_CELL_SCOPE: mark_vs(vm, ((js_scope_names*) c)->names, c->aux); break;  // flags are numbers
    case JS_CELL_ENV: {
        js_env* e = (js_env*) c;
        push_mark(vm, (js_cell*) e->parent);
        push_mark(vm, (js_cell*) e->names);
        mark_v(vm, e->obj);
        mark_vs(vm, e->slots, c->aux);
        break;
    }
    case JS_CELL_CODE: {
        js_code* k = (js_code*) c;
        mark_vs(vm, k->consts, k->nconsts);
        push_mark(vm, (js_cell*) k->fenv_names);
        mark_v(vm, k->name);
        mark_v(vm, k->source);
        push_mark(vm, (js_cell*) k->realm);
        break;
    }
    case JS_CELL_OBJECT: {
        js_object* o = (js_object*) c;
        push_mark(vm, (js_cell*) o->proto);
        for (uint32_t i = 0; i < o->pcount; i++) {
            mark_v(vm, o->props[i].key);
            mark_v(vm, o->props[i].value);
            mark_v(vm, o->props[i].set);
        }
        mark_vs(vm, o->elems, o->elen);
        switch (c->cls) {
        case JS_CLASS_FUNCTION: {
            js_function* f = (js_function*) o;
            push_mark(vm, (js_cell*) f->code);
            push_mark(vm, (js_cell*) f->env);
            mark_v(vm, f->this_val);
            mark_v(vm, f->home);
            mark_v(vm, f->new_target);
            mark_v(vm, f->fields);
            break;
        }
        case JS_CLASS_NATIVE:
            mark_vs(vm, ((js_native*) o)->slots, 4);
            push_mark(vm, (js_cell*) ((js_native*) o)->realm);
            break;
        case JS_CLASS_HOST: mark_v(vm, ((js_host*) o)->extra); break;
        case JS_CLASS_REALM: {
            js_realm* r = (js_realm*) o;
            push_mark(vm, (js_cell*) r->global);
            push_mark(vm, (js_cell*) r->global_env);
            for (int i = 0; i < 64; i++) {
                push_mark(vm, (js_cell*) r->proto[i]);
                push_mark(vm, (js_cell*) r->ctor[i]);
            }
            mark_v(vm, r->eval_fn);
            mark_v(vm, r->throw_type_error);
            break;
        }
        case JS_CLASS_BOUND: {
            js_bound* b = (js_bound*) o;
            mark_v(vm, b->target);
            mark_v(vm, b->this_val);
            mark_vs(vm, b->argv, b->argc);
            break;
        }
        case JS_CLASS_BOOLEAN: case JS_CLASS_NUMBER: case JS_CLASS_STRING: case JS_CLASS_SYMBOL: case JS_CLASS_DATE:
            mark_v(vm, ((js_wrapper*) o)->value);
            break;
        case JS_CLASS_MAPPED_ARGUMENTS: push_mark(vm, (js_cell*) ((js_arguments*) o)->env); break;
        case JS_CLASS_REGEXP:
            mark_v(vm, ((js_regexp_obj*) o)->source);
            mark_v(vm, ((js_regexp_obj*) o)->flags);
            break;
        case JS_CLASS_MAP: case JS_CLASS_SET: case JS_CLASS_WEAKMAP: case JS_CLASS_WEAKSET: {
            js_map* m = (js_map*) o;
            mark_vs(vm, m->keys, m->len);
            if (m->vals) mark_vs(vm, m->vals, m->len);
            break;
        }
        case JS_CLASS_TYPED_ARRAY: case JS_CLASS_DATA_VIEW: mark_v(vm, ((js_typed_array*) o)->buffer); break;
        case JS_CLASS_ITER_HELPER: case JS_CLASS_ITER_WRAP: {
            js_iter_helper* h = (js_iter_helper*) o;
            mark_v(vm, h->iter);
            mark_v(vm, h->next);
            mark_v(vm, h->fn);
            mark_v(vm, h->inner);
            mark_v(vm, h->inner_next);
            break;
        }
        case JS_CLASS_MODULE: {
            js_module* m = (js_module*) o;
            push_mark(vm, (js_cell*) m->init);
            push_mark(vm, (js_cell*) m->body);
            push_mark(vm, (js_cell*) m->env);
            mark_v(vm, m->url);
            mark_v(vm, m->desc);
            mark_v(vm, m->requested);
            mark_v(vm, m->imports);
            mark_v(vm, m->ns);
            mark_v(vm, m->meta);
            mark_v(vm, m->error);
            mark_v(vm, m->cap);
            mark_v(vm, m->async_parents);
            mark_v(vm, m->cycle_root);
            mark_v(vm, m->json);
            break;
        }
        case JS_CLASS_NAMESPACE:
            mark_v(vm, ((js_namespace*) o)->module);
            mark_v(vm, ((js_namespace*) o)->names);
            break;
        case JS_CLASS_PROXY:
            mark_v(vm, ((js_proxy*) o)->target);
            mark_v(vm, ((js_proxy*) o)->handler);
            break;
        case JS_CLASS_PROMISE:
            mark_v(vm, ((js_promise*) o)->result);
            mark_v(vm, ((js_promise*) o)->reactions);
            break;
        case JS_CLASS_GENERATOR: {
            js_generator* g = (js_generator*) o;
            mark_v(vm, g->promise);
            mark_v(vm, g->queue);
            mark_vs(vm, g->stack, g->nstack);
            push_mark(vm, (js_cell*) g->frame.code);
            push_mark(vm, (js_cell*) g->frame.func);
            push_mark(vm, (js_cell*) g->frame.env);
            mark_v(vm, g->frame.this_val);
            mark_v(vm, g->frame.new_target);
            for (uint32_t i = 0; i < g->ntries; i++) push_mark(vm, (js_cell*) g->tries[i].env);
            break;
        }
        case JS_CLASS_FOR_IN: case JS_CLASS_ARRAY_ITERATOR: case JS_CLASS_STRING_ITERATOR:
        case JS_CLASS_REGEXP_STRING_ITERATOR: case JS_CLASS_ASYNC_FROM_SYNC: case JS_CLASS_MAP_ITERATOR:
        case JS_CLASS_DISPOSABLE: {
            js_for_in* f = (js_for_in*) o;
            mark_v(vm, f->obj);
            mark_v(vm, f->keys);
            mark_v(vm, f->visited);
            break;
        }
        }
        break;
    }
    }
}

static void drain(js_vm* vm) {
    while (vm->mark_len) {
        js_cell* c = (js_cell*) ((void**) vm->mark_stack)[--vm->mark_len];
        trace(vm, c);
    }
}

static void scan_word(js_vm* vm, uint64_t w) {
    uint64_t t = w >> 48;
    if (t == JSV_TAG_STR || t == JSV_TAG_OBJ || t == JSV_TAG_SYM || t == JSV_TAG_BIG) w &= 0xFFFFFFFFFFFFull;
    if (w < 4096) return;
    js_cell* c = cell_at(vm, (uintptr_t) w);
    if (c && c->type >= JS_CELL_STRING) push_mark(vm, c);
}

// Visits every cell of the heap.
#define FOR_EACH_CELL(vm, c, body)                                                              \
    for (uint32_t k_ = 0; k_ < (vm)->nchunks; k_++) {                                         \
        js_chunk* ch_ = (vm)->chunks[k_];                                                     \
        for (uint32_t pg_ = 0; pg_ < ch_->npages;) {                                          \
            js_page* d_ = &ch_->pages[pg_];                                                   \
            uint8_t* st_ = ch_->base + ((uint64_t) pg_ << PAGE_SHIFT);                        \
            if (d_->kind == PG_LARGE) {                                                       \
                js_cell* c = (js_cell*) st_;                                                  \
                body;                                                                         \
                pg_ += d_->head;                                                              \
            } else if (d_->kind == PG_SMALL) {                                                \
                uint32_t cs_ = class_size(d_->cls);                                           \
                uint64_t bytes_ = (uint64_t) d_->head << PAGE_SHIFT;                          \
                for (uint64_t o_ = 0; o_ + cs_ <= bytes_; o_ += cs_) {                        \
                    js_cell* c = (js_cell*) (st_ + o_);                                       \
                    body;                                                                     \
                }                                                                             \
                pg_ += d_->head;                                                              \
            } else {                                                                          \
                pg_++;                                                                        \
            }                                                                                 \
        }                                                                                     \
    }

static void finalize(js_vm* vm, js_cell* c) {
    if (c->type == JS_CELL_OBJECT) {
        js_object* o = (js_object*) c;
        js_buf_free(vm, o->props);
        js_buf_free(vm, o->index);
        js_buf_free(vm, o->elems);
        if (c->cls == JS_CLASS_BOUND) js_buf_free(vm, ((js_bound*) o)->argv);
        if (c->cls == JS_CLASS_MAPPED_ARGUMENTS) js_buf_free(vm, ((js_arguments*) o)->map);
        if (c->cls == JS_CLASS_REGEXP) js_buf_free(vm, ((js_regexp_obj*) o)->prog);
        if (c->cls == JS_CLASS_MAP || c->cls == JS_CLASS_SET || c->cls == JS_CLASS_WEAKMAP || c->cls == JS_CLASS_WEAKSET) {
            js_buf_free(vm, ((js_map*) o)->keys);
            js_buf_free(vm, ((js_map*) o)->vals);
            js_buf_free(vm, ((js_map*) o)->index);
        }
        if (c->cls == JS_CLASS_ARRAY_BUFFER) js_buf_free(vm, ((js_array_buffer*) o)->data);
        if (c->cls == JS_CLASS_GENERATOR) {
            js_buf_free(vm, ((js_generator*) o)->stack);
            js_buf_free(vm, ((js_generator*) o)->tries);
        }
    } else if (c->type == JS_CELL_CODE) {
        js_code* k = (js_code*) c;
        js_buf_free(vm, k->bc);
        js_buf_free(vm, k->consts);
        js_buf_free(vm, k->handlers);
        js_buf_free(vm, k->lines);
    }
}

// Reads every word of the C stack, other frames' redzones included: the host
// build's AddressSanitizer is told not to check it.
#if defined(__SANITIZE_ADDRESS__)
__attribute__((no_sanitize("address")))
#endif
__attribute__((noinline)) static void scan_c_stack(js_vm* vm) {
    __builtin_unwind_init();  // callee-saved registers onto the stack
    volatile uintptr_t here = 0;
    uintptr_t lo = (uintptr_t) &here & ~(uintptr_t) 7;
    for (uintptr_t a = lo; a + 8 <= vm->stack_top; a += 8) scan_word(vm, *(volatile uint64_t*) a);
}

void js_gc(js_vm* vm) {
    if (vm->gc_running || vm->no_gc || vm->stack_top == 0) return;
    vm->gc_running = true;
    vm->gc_count++;
    vm->mark_len = 0;
    vm->mark_overflow = false;
    // roots
    mark_vs(vm, vm->stack, vm->sp);
    for (uint32_t i = 0; i < vm->nframes; i++) {
        js_frame* f = &vm->frames[i];
        push_mark(vm, (js_cell*) f->code);
        push_mark(vm, (js_cell*) f->func);
        push_mark(vm, (js_cell*) f->env);
        mark_v(vm, f->this_val);
        mark_v(vm, f->new_target);
        push_mark(vm, (js_cell*) f->caller_realm);
    }
    for (uint32_t i = 0; i < vm->ntries; i++) push_mark(vm, (js_cell*) vm->tries[i].env);
    mark_v(vm, vm->exc);
    push_mark(vm, (js_cell*) vm->realm);
    push_mark(vm, (js_cell*) vm->global);
    push_mark(vm, (js_cell*) vm->global_env);
    push_mark(vm, (js_cell*) vm->symbol_registry);
    for (uint32_t i = 0; i < 64; i++) {
        push_mark(vm, (js_cell*) vm->proto[i]);
        push_mark(vm, (js_cell*) vm->ctor[i]);
    }
    mark_vs(vm, vm->sym, 16);
    mark_vs(vm, vm->atom_cache, 256);
    mark_v(vm, vm->eval_fn);
    mark_v(vm, vm->throw_type_error);
    mark_v(vm, vm->jobs);
    mark_v(vm, vm->modules);
    mark_v(vm, vm->script_url);
    mark_v(vm, vm->host_roots);
    scan_c_stack(vm);
    drain(vm);
    while (vm->mark_overflow) {
        vm->mark_overflow = false;
        FOR_EACH_CELL(vm, c, if (c->type > JS_CELL_STRING && c->mark) trace(vm, c); drain(vm));
    }
    // atoms are weak
    js_intern_sweep(vm);
    // sweep
    uint64_t live = 0;
    FOR_EACH_CELL(vm, c, {
        if (c->type >= JS_CELL_STRING) {
            if (c->mark) {
                c->mark = 0;
            } else {
                finalize(vm, c);
                c->type = JS_CELL_FREE;
            }
        }
    });
    // rebuild free lists (finalizers freed buffers onto the old ones); free whole runs
    for (uint32_t i = 0; i < NCLASSES; i++) vm->free_lists[i] = 0;
    for (uint32_t k = 0; k < vm->nchunks; k++) {
        js_chunk* ch = vm->chunks[k];
        for (uint32_t pg = 0; pg < ch->npages;) {
            js_page* d = &ch->pages[pg];
            uint8_t* st = ch->base + ((uint64_t) pg << PAGE_SHIFT);
            uint32_t n = d->kind == PG_FREE || d->kind == PG_TAIL ? 1 : d->head;
            if (d->kind == PG_LARGE) {
                js_cell* c = (js_cell*) st;
                if (c->type == JS_CELL_FREE) {
                    for (uint32_t i = 0; i < n; i++) ch->pages[pg + i].kind = PG_FREE;
                    ch->free_pages += n;
                } else {
                    live += (uint64_t) n << PAGE_SHIFT;
                }
            } else if (d->kind == PG_SMALL) {
                uint32_t cs = class_size(d->cls);
                uint64_t bytes = (uint64_t) n << PAGE_SHIFT;
                bool any = false;
                for (uint64_t o = 0; o + cs <= bytes; o += cs)
                    if (((js_cell*) (st + o))->type != JS_CELL_FREE) any = true;
                if (!any) {
                    for (uint32_t i = 0; i < n; i++) ch->pages[pg + i].kind = PG_FREE;
                    ch->free_pages += n;
                } else {
                    for (uint64_t o = bytes / cs * cs; o >= cs;) {
                        o -= cs;
                        free_cell* f = (free_cell*) (st + o);
                        if (f->h.type == JS_CELL_FREE) {
                            f->next = (free_cell*) vm->free_lists[d->cls];
                            vm->free_lists[d->cls] = f;
                        } else {
                            live += cs;
                        }
                    }
                }
            }
            pg += n;
        }
    }
    vm->live_after_gc = live;
    vm->allocated = 0;
    vm->gc_threshold = live > (4u << 20) ? live : (4u << 20);
    vm->gc_running = false;
}

void js_gc_maybe(js_vm* vm) {
    if (vm->allocated > vm->gc_threshold) js_gc(vm);
}
