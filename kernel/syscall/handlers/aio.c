#include "aio.h"
#include "../../sched/task.h"
#include "../user_ptr.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/ipc/aio/aio.h"
#include "../../../proc/ipc/pipe/pipe.h"

// Layout shared with proc/gui_toolkit/aio.h's gt_aio_submit_args.
typedef struct __attribute__((packed)) {
    uint32_t op;             // AIO_OP_*
    int32_t target_handle;  // a File handle (file ops) or Pipe handle (pipe read)
    uint64_t buf;
    uint32_t len;
    uint64_t tag;
} aio_submit_args;

bool syscall_aio(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    (void) a3;
    int caller_process = g_tasks[g_current_task].process_index;
    if (num < 114 || num > 118) {
        return false;
    }
    *result = (uint64_t) -1;
    if (caller_process < 0) {
        return true;
    }
    if (num == 114) {
        // cq_create() -> handle. SEND = may submit into it, RECEIVE = may reap.
        int cq = cq_create(caller_process);
        if (cq < 0) {
            return true;
        }
        int obj = alloc_object(OBJ_COMPLETION_QUEUE, cq);
        if (obj < 0) {
            cq_destroy(cq);
            return true;
        }
        int h = alloc_handle(caller_process, obj, RIGHT_SEND | RIGHT_RECEIVE);
        if (h < 0) {
            free_object(obj);
            cq_destroy(cq);
            return true;
        }
        *result = (uint64_t) h;
        return true;
    }
    if (num == 115) {
        // aio_submit(cq_handle, aio_submit_args*) -> 0 / -1
        int cq = object_from_handle(caller_process, (int) a1, OBJ_COMPLETION_QUEUE, RIGHT_SEND);
        if (cq < 0 || !user_ptr(a2)) {
            return true;
        }
        // Copied once: another thread can't swap the buffer after its check.
        aio_submit_args args_copy = *(aio_submit_args*) a2;
        aio_submit_args* args = &args_copy;
        int target = -1;
        if (args->op == AIO_OP_FILE_READ) {
            target = object_from_handle(caller_process, args->target_handle, OBJ_FILE, RIGHT_READ);
        } else if (args->op == AIO_OP_FILE_WRITE) {
            target = object_from_handle(caller_process, args->target_handle, OBJ_FILE, RIGHT_WRITE);
        } else if (args->op == AIO_OP_PIPE_READ) {
            target = object_from_handle(caller_process, args->target_handle, OBJ_PIPE, RIGHT_RECEIVE);
        }
        if (target < 0 || !user_buf(args->buf, args->len)) {
            return true;
        }
        int ok = aio_submit(caller_process, cq, (int) args->op, target, args->buf, args->len, args->tag);
        *result = (uint64_t) (int64_t) ok;
        return true;
    }
    if (num == 116 || num == 117) {
        // cq_poll / cq_wait(cq_handle, aio_completion* out) -> 1 got one,
        // 0 empty (poll only), -1 error (wait: nothing in flight)
        int cq = object_from_handle(caller_process, (int) a1, OBJ_COMPLETION_QUEUE, RIGHT_RECEIVE);
        aio_completion* out = (aio_completion*) a2;
        if (cq < 0 || !user_ptr(a2)) {
            return true;
        }
        int r = num == 116 ? cq_poll(caller_process, cq, out) : cq_wait(caller_process, cq, out);
        *result = (uint64_t) (int64_t) r;
        return true;
    }
    // 118: pipe_read_wait(pipe_handle, buf, len) - the synchronous form of
    // syscall 54: blocks until the pipe holds at least one byte, then reads.
    int pipe_index = object_from_handle(caller_process, (int) a1, OBJ_PIPE, RIGHT_RECEIVE);
    if (pipe_index < 0 || a3 == 0 || !user_ptr(a2)) {
        return true;
    }
    uint32_t n = 0;
    while (n == 0) {
        wait_until_true(&g_pipes[pipe_index].nonempty);
        n = pipe_read(pipe_index, (uint8_t*) a2, (uint32_t) a3);  // another reader may have won the race: loop
    }
    *result = n;
    return true;
}
