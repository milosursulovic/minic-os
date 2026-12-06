#include "ring3prog_common.h"

// trigger 37's spinning threads - deliberately never yield or block.
#define PRIO_HIGH 3
static volatile bool g_prio_stop;

static void prio_spin_entry(void) {
    while (!g_prio_stop) {
    }
    gt_thread_exit();
}

// trigger 42's synchronous pipe reader thread.
static int g_aio_sync_pipe;
static volatile int g_aio_sync_n;
static volatile uint64_t g_aio_sync_done_tick;
static uint8_t g_aio_sync_buf[16];

static void aio_sync_reader_entry(void) {
    int n = gt_pipe_read_wait(g_aio_sync_pipe, g_aio_sync_buf, 15);
    g_aio_sync_buf[n > 0 ? n : 0] = 0;
    g_aio_sync_done_tick = gt_get_ticks();
    g_aio_sync_n = n;
    gt_thread_exit();
}

// Extracted from the former single ring3prog.c (1380 lines) - see that
// file's own header comment and ring3prog_common.h for the split rationale.
// Returns true if trigger_value matched one of this group's own triggers
// (and was therefore handled - some branches below never return at all,
// looping forever, exactly as in the original single-file version).
// --- trigger 46 (ring3smp): SMP + CPU affinity (Faza I point 1) ---

// CPU 0 is left out: the kernel's own tasks (all pinned there, including
// the always-busy demo task3) keep it saturated, which would measure them
// rather than the APs.
#define SMP_WORKERS 3
#define SMP_PHASE_TICKS 200

static volatile int g_smp_next_id;
static volatile uint32_t g_smp_mask[SMP_WORKERS];
static volatile int g_smp_cpu_lo[SMP_WORKERS];
static volatile int g_smp_cpu_hi[SMP_WORKERS];
static volatile uint64_t g_smp_sink[SMP_WORKERS];
static volatile int g_smp_migrate_before;
static volatile int g_smp_migrate_after;

static void smp_note_cpu(int id) {
    int cpu = gt_current_cpu();
    if (cpu < g_smp_cpu_lo[id]) {
        g_smp_cpu_lo[id] = cpu;
    }
    if (cpu > g_smp_cpu_hi[id]) {
        g_smp_cpu_hi[id] = cpu;
    }
}

// Pins itself to its mask, then burns a fixed amount of pure user-mode
// work, sampling which CPU it's on as it goes.
static volatile bool g_smp_stop;
static volatile bool g_smp_go;
static volatile uint64_t g_smp_iterations[SMP_WORKERS];

// Pins itself to its mask, waits for the start signal, then burns pure
// user-mode work until told to stop, counting iterations and sampling
// which CPU it's on now and then (each sample is a syscall, which can
// wait on the big kernel lock - so only a handful).
static void smp_worker_entry(void) {
    int id = __atomic_fetch_add(&g_smp_next_id, 1, __ATOMIC_SEQ_CST);
    gt_thread_set_affinity(GT_THREAD_SELF, g_smp_mask[id]);
    g_smp_cpu_lo[id] = 99;
    g_smp_cpu_hi[id] = -1;
    while (!g_smp_go) {
    }
    uint64_t x = (uint64_t) id + 1;
    uint64_t i = 0;
    while (!g_smp_stop) {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        if ((i & 0xFFFFFF) == 0) {
            smp_note_cpu(id);
        }
        i = i + 1;
    }
    smp_note_cpu(id);
    g_smp_sink[id] = x;
    g_smp_iterations[id] = i;
    gt_thread_exit();
}

// CPU time (timer ticks charged) the last phase's workers used in total,
// and the wall time it ran for.
static uint64_t g_smp_cpu_ticks;
static uint64_t g_smp_wall_ticks;

// Waits by polling the tick count: the worker thread handles fill this
// process's small handle table, so a Timer-based sleep can't be had.
static void smp_wait_ticks(uint64_t ticks) {
    uint64_t start = gt_get_ticks();
    while (gt_get_ticks() - start < ticks) {
    }
}

// Runs SMP_WORKERS workers with the given masks for SMP_PHASE_TICKS;
// returns the iterations they completed in total. The caller stays on
// CPU 0, out of the workers' way.
static uint64_t smp_run_phase(const uint32_t* masks) {
    g_smp_next_id = 0;
    g_smp_stop = false;
    g_smp_go = false;
    int w = 0;
    while (w < SMP_WORKERS) {
        g_smp_mask[w] = masks[w];
        w = w + 1;
    }
    int handles[SMP_WORKERS];
    w = 0;
    while (w < SMP_WORKERS) {
        handles[w] = gt_thread_create((uint64_t) &smp_worker_entry);
        w = w + 1;
    }
    smp_wait_ticks(5);  // let them all reach their CPUs first
    uint64_t start = gt_get_ticks();
    g_smp_go = true;
    smp_wait_ticks(SMP_PHASE_TICKS);
    g_smp_stop = true;
    g_smp_wall_ticks = gt_get_ticks() - start;
    uint64_t total = 0;
    g_smp_cpu_ticks = 0;
    w = 0;
    while (w < SMP_WORKERS) {
        gt_thread_join(handles[w]);
        total = total + g_smp_iterations[w];
        g_smp_cpu_ticks = g_smp_cpu_ticks + gt_thread_query(handles[w], GT_THREAD_TICKS_RUN);
        gt_handle_close(handles[w]);  // the process handle table is small
        w = w + 1;
    }
    return total;
}

// Starts on CPU 2, moves itself to CPU 3 mid-run.
static void smp_migrate_entry(void) {
    gt_thread_set_affinity(GT_THREAD_SELF, 1u << 2);
    g_smp_migrate_before = gt_current_cpu();
    gt_thread_set_affinity(GT_THREAD_SELF, 1u << 3);
    g_smp_migrate_after = gt_current_cpu();
    gt_thread_exit();
}

// Pins itself to CPU 3 and spins until its process dies around it.
static void smp_spin_entry(void) {
    gt_thread_set_affinity(GT_THREAD_SELF, 1u << 3);
    for (;;) {
        g_smp_sink[0] = g_smp_sink[0] + 1;
    }
}

// TLB shootdown check: pinned to CPU 2, keeps reading the first word of
// the page at g_smp_tlb_page until it reads the value the main thread
// puts in the page it maps there next.
static volatile uint64_t g_smp_tlb_page;
static volatile uint64_t g_smp_tlb_seen;
static volatile bool g_smp_tlb_stop;
static volatile bool g_smp_tlb_go;
static volatile bool g_smp_tlb_paused;

// Reads only while g_smp_tlb_go is set; acknowledges a pause, so the main
// thread knows it stopped touching the page (its translation stays
// cached in CPU 2's TLB meanwhile).
static void smp_tlb_reader_entry(void) {
    gt_thread_set_affinity(GT_THREAD_SELF, 1u << 2);
    while (!g_smp_tlb_stop) {
        if (g_smp_tlb_go) {
            g_smp_tlb_paused = false;
            g_smp_tlb_seen = *(volatile uint64_t*) g_smp_tlb_page;
        } else {
            g_smp_tlb_paused = true;
        }
    }
    gt_thread_exit();
}

bool run_trigger_ipc(uint64_t trigger_value) {
    if (trigger_value == 19) {
        // trigger 19 (ring3shm): real frame-backed SharedMemory
        // (proc/ipc/shared_memory/shared_memory.h) - the same physical
        // frames mapped at two different virtual addresses in this
        // process, plus (structurally) into a freshly-spawned child's
        // address space.
        int shm_handle = gt_shm_create(8192);
        do_syscall(1, (uint64_t) "shm_create() handle=0x", (uint64_t) shm_handle, 0);

        uint64_t vaddr1 = 0x80300000;
        uint64_t vaddr2 = 0x80400000;
        bool mapped1 = gt_shm_map(shm_handle, vaddr1);
        do_syscall(1, (uint64_t) "shm_map(vaddr1) ok=0x", (uint64_t) mapped1, 0);

        uint8_t* through1 = (uint8_t*) vaddr1;
        const char* pattern = "shared memory works";
        int i = 0;
        while (pattern[i] != '\0') {
            through1[i] = (uint8_t) pattern[i];
            i = i + 1;
        }
        through1[i] = 0;

        bool mapped2 = gt_shm_map(shm_handle, vaddr2);
        do_syscall(1, (uint64_t) "shm_map(vaddr2) ok=0x", (uint64_t) mapped2, 0);
        uint8_t* through2 = (uint8_t*) vaddr2;
        do_syscall(1, (uint64_t) "read through vaddr2: ", 0, 0);
        do_syscall(1, (uint64_t) through2, 0, 0);

        process child_image;
        child_image.path = "/system/testprog.bin";
        uint64_t child_task_index = process_spawn(&child_image, RING3PROG_LOAD_VADDR, RING3PROG_STACK_VADDR);
        bool mapped_into_child = gt_shm_map_into(shm_handle, child_task_index, vaddr1);
        do_syscall(1, (uint64_t) "shm_map_into(child) ok=0x", (uint64_t) mapped_into_child, 0);
    } else if (trigger_value == 20) {
        // trigger 20 (ring3tcpserver): a real generic Socket object
        // (proc/ipc/socket/socket.h) - genuine TCP server listen/accept
        // over kernel/net/tcp/tcp.c's real server-side handshake, echoed
        // back to whatever real external client connects (see the
        // kernel-qemu-test hostfwd verification for this trigger).
        int listen_handle = gt_socket_listen(9000);
        do_syscall(1, (uint64_t) "socket_listen(9000) handle=0x", (uint64_t) listen_handle, 0);

        int conn_handle = gt_socket_accept(listen_handle);
        do_syscall(1, (uint64_t) "socket_accept() handle=0x", (uint64_t) conn_handle, 0);

        if (conn_handle >= 0) {
            int round = 0;
            while (round < 3) {
                uint8_t buf[128];
                int n = gt_socket_receive(conn_handle, buf, 127);
                if (n <= 0) {
                    do_syscall(1, (uint64_t) "socket_receive() n=0x", (uint64_t) n, 0);
                    round = 3;  // stop - client done or timed out
                } else {
                    buf[n] = 0;
                    do_syscall(1, (uint64_t) "socket_receive() n=0x", (uint64_t) n, 0);
                    do_syscall(1, (uint64_t) &buf[0], 0, 0);
                    gt_socket_send(conn_handle, buf, (uint16_t) n);  // echo back
                    round = round + 1;
                }
            }
            gt_socket_close(conn_handle);
        }
    } else if (trigger_value == 23) {
        // trigger 23 (ring3thread): real Thread object (syscalls 71-73,
        // kernel/sched/task.c's thread_join()) - a second task sharing
        // THIS process's own address space, not a whole new process.
        do_syscall(1, (uint64_t) "counter before create=0x", g_thread_counter, 0);

        int thread_handle = gt_thread_create((uint64_t) &thread_counter_entry);
        do_syscall(1, (uint64_t) "gt_thread_create() handle=0x", (uint64_t) thread_handle, 0);

        // Real race window, deliberately printed (not asserted) - the
        // spawned thread may or may not have run yet by this exact point,
        // same as any real concurrent scheduler. The join below is the
        // real synchronization point, not this line.
        do_syscall(1, (uint64_t) "counter right after create=0x", g_thread_counter, 0);

        gt_thread_join(thread_handle);
        do_syscall(1, (uint64_t) "counter after join=0x", g_thread_counter, 0);
    } else if (trigger_value == 24) {
        // trigger 24 (ring3sync): real Event/Mutex/Timer objects
        // (syscalls 74-82), built on trigger 23's own Thread object.
        g_sync_mutex_handle = gt_mutex_create();
        int t1 = gt_thread_create((uint64_t) &sync_counter_entry);
        int t2 = gt_thread_create((uint64_t) &sync_counter_entry);
        gt_thread_join(t1);
        gt_thread_join(t2);
        do_syscall(1, (uint64_t) "mutex protected_counter=0x", g_protected_counter, 0);
        do_syscall(1, (uint64_t) "mutex unprotected_counter=0x", g_unprotected_counter, 0);

        g_sync_event_handle = gt_event_create();
        g_event_work_done = false;
        int t3 = gt_thread_create((uint64_t) &event_signal_entry);
        gt_event_wait(g_sync_event_handle);
        do_syscall(1, (uint64_t) "event work_done after wait=0x", (uint64_t) g_event_work_done, 0);
        gt_thread_join(t3);

        int timer_handle = gt_timer_create(50);
        uint64_t ticks_before = gt_get_ticks();
        gt_timer_wait(timer_handle);
        uint64_t ticks_after = gt_get_ticks();
        do_syscall(1, (uint64_t) "timer ticks_before=0x", ticks_before, 0);
        do_syscall(1, (uint64_t) "timer ticks_after=0x", ticks_after, 0);
        do_syscall(1, (uint64_t) "timer elapsed=0x", ticks_after - ticks_before, 0);
    } else if (trigger_value == 25) {
        // trigger 25 (ring3shmsync, the parent/initiator role): real
        // cross-process SharedMemory, synchronized via Mutex/Event
        // (syscalls 74-82) and a new atomic 3-handle grant (syscall 84) -
        // Faza I point 8. Needs /system/testprog.bin to already exist
        // (run `install` first), same precondition trigger 19 already has.
        // The spawned child recognizes its own worker role via a pre-
        // check at the very top of THIS SAME _start() (see there for why
        // a channel-based handoff can't work here at all: channel_open()
        // only ever grants RIGHT_RECEIVE, by design, so ring3 code can
        // never successfully channel_send() to itself either).
        int shm_handle = gt_shm_create(4096);
        int event_handle = gt_event_create();
        int mutex_handle = gt_mutex_create();
        do_syscall(1, (uint64_t) "shm_handle=0x", (uint64_t) shm_handle, 0);
        do_syscall(1, (uint64_t) "event_handle=0x", (uint64_t) event_handle, 0);
        do_syscall(1, (uint64_t) "mutex_handle=0x", (uint64_t) mutex_handle, 0);

        process child_image;
        child_image.path = "/system/testprog.bin";
        uint64_t child_task_index = process_spawn(&child_image, RING3PROG_LOAD_VADDR, RING3PROG_STACK_VADDR);
        do_syscall(1, (uint64_t) "shmsync child_task_index=0x", child_task_index, 0);

        // Granted atomically - see syscall 84's own comment for why three
        // separate grant calls would leave a real, ring3-observable
        // partial-grant window. Lands deterministically at handle 1/2/3
        // (handle 0 = self, always granted first by spawn_process()) -
        // the child's own pre-check at the very top of _start() (before
        // it ever reaches its own file_write()) relies on this.
        bool granted = gt_handle_grant3((int) shm_handle, (int) event_handle, (int) mutex_handle, child_task_index);
        do_syscall(1, (uint64_t) "granted child handles ok=0x", (uint64_t) granted, 0);

        // Real synchronization point - blocks until the child has
        // actually written and signaled, not a fixed delay.
        gt_event_wait(event_handle);
        do_syscall(1, (uint64_t) "parent observed child signal", 0, 0);

        bool mapped = gt_shm_map(shm_handle, SHM_SYNC_VADDR);
        do_syscall(1, (uint64_t) "parent shm_map ok=0x", (uint64_t) mapped, 0);
        do_syscall(1, (uint64_t) "parent read from child: ", 0, 0);
        do_syscall(1, (uint64_t) SHM_SYNC_VADDR, 0, 0);
    } else if (trigger_value == 27) {
        // trigger 27 (ring3msg) - Faza I point 8 item 4: a real
        // structured Channel payload, beyond one raw uint64_t. channel_receive_full()
        // above already read the WHOLE message (trigger value + extra
        // payload) in one shot - g_msg_extra_len/g_msg_buf[8..] hold the
        // structured part the shell's ring3msg command appended after
        // the trigger value.
        char buf[RING3_MSG_BUF_MAX];
        uint32_t i = 0;
        while (i < g_msg_extra_len) {
            buf[i] = (char) g_msg_buf[8 + i];
            i = i + 1;
        }
        buf[g_msg_extra_len] = '\0';
        do_syscall(1, (uint64_t) "ring3msg extra_len=0x", (uint64_t) g_msg_extra_len, 0);
        do_syscall(1, (uint64_t) "ring3msg payload: ", 0, 0);
        do_syscall(1, (uint64_t) &buf[0], 0, 0);
    } else if (trigger_value == 28) {
        // trigger 28 (ring3objs) - Faza I point 2 item 5: real Directory/
        // Device object types, handle+rights gated (syscalls 87-92)
        // instead of the older raw dir_path+index (syscall 37) / raw
        // device index (syscall 64).
        int dir_handle = gt_directory_open("/system");
        do_syscall(1, (uint64_t) "dir_handle=0x", (uint64_t) dir_handle, 0);
        char entry_name[64];
        uint32_t entry_size;
        bool entry_is_dir;
        while (gt_directory_read_next(dir_handle, &entry_name[0], &entry_size, &entry_is_dir)) {
            do_syscall(1, (uint64_t) "  entry: ", 0, 0);
            do_syscall(1, (uint64_t) &entry_name[0], 0, 0);
            do_syscall(1, (uint64_t) "    size=0x", (uint64_t) entry_size, 0);
            do_syscall(1, (uint64_t) "    is_dir=0x", (uint64_t) entry_is_dir, 0);
        }
        gt_directory_close(dir_handle);
        do_syscall(1, (uint64_t) "directory listing done", 0, 0);

        int device_handle = gt_device_open(0);
        do_syscall(1, (uint64_t) "device_handle=0x", (uint64_t) device_handle, 0);
        char device_name[32];
        int device_category;
        uint32_t device_info;
        bool queried = gt_device_query(device_handle, &device_name[0], &device_category, &device_info);
        do_syscall(1, (uint64_t) "device_query ok=0x", (uint64_t) queried, 0);
        do_syscall(1, (uint64_t) "device name: ", 0, 0);
        do_syscall(1, (uint64_t) &device_name[0], 0, 0);
        do_syscall(1, (uint64_t) "device category=0x", (uint64_t) device_category, 0);
        do_syscall(1, (uint64_t) "device info=0x", (uint64_t) device_info, 0);
        gt_device_close(device_handle);
    } else if (trigger_value == 37) {
        // trigger 37 (ring3prio): real weighted thread priority (Faza I
        // point 3, syscalls 106-107). Two threads that never yield - the
        // only thing ending their turn is the timer ISR's preemption - one
        // at priority 1, one at PRIO_HIGH. Each turn charges exactly
        // `priority` ticks, and round-robin gives both the same number of
        // turns (+-1 at the window edges), so over any window the kernel's
        // own per-thread tick count must satisfy
        // |high_ticks - PRIO_HIGH * low_ticks| <= PRIO_HIGH.
        do_syscall(1, (uint64_t) "self priority=0x", gt_thread_query(GT_THREAD_SELF, GT_THREAD_PRIORITY), 0);
        do_syscall(1, (uint64_t) "set priority 0 rejected=0x", (uint64_t) !gt_thread_set_priority(GT_THREAD_SELF, 0), 0);
        do_syscall(1, (uint64_t) "set priority 9 rejected=0x", (uint64_t) !gt_thread_set_priority(GT_THREAD_SELF, 9), 0);

        g_prio_stop = false;
        int low = gt_thread_create((uint64_t) &prio_spin_entry);
        int high = gt_thread_create((uint64_t) &prio_spin_entry);
        // Priority only arbitrates between threads sharing a CPU - on an
        // SMP machine the two would otherwise just run side by side on
        // different CPUs. Pin both to the same one (CPU 1 when there is
        // one: CPU 0 also carries every kernel task).
        uint32_t shared_cpu = gt_cpu_count() > 1 ? (1u << 1) : 1u;
        gt_thread_set_affinity(low, shared_cpu);
        gt_thread_set_affinity(high, shared_cpu);
        bool set_low = gt_thread_set_priority(low, 1);
        bool set_high = gt_thread_set_priority(high, PRIO_HIGH);
        do_syscall(1, (uint64_t) "set low/high ok=0x", (uint64_t) (set_low && set_high), 0);
        do_syscall(1, (uint64_t) "high priority readback=0x", gt_thread_query(high, GT_THREAD_PRIORITY), 0);

        uint64_t low_start = gt_thread_query(low, GT_THREAD_TICKS_RUN);
        uint64_t high_start = gt_thread_query(high, GT_THREAD_TICKS_RUN);
        int timer_handle = gt_timer_create(300);
        gt_timer_wait(timer_handle);
        uint64_t low_ticks = gt_thread_query(low, GT_THREAD_TICKS_RUN) - low_start;
        uint64_t high_ticks = gt_thread_query(high, GT_THREAD_TICKS_RUN) - high_start;
        g_prio_stop = true;
        gt_thread_join(low);
        gt_thread_join(high);

        do_syscall(1, (uint64_t) "low ticks=0x", low_ticks, 0);
        do_syscall(1, (uint64_t) "high ticks=0x", high_ticks, 0);
        int64_t diff = (int64_t) high_ticks - (int64_t) (PRIO_HIGH * low_ticks);
        bool ratio_ok = low_ticks > 0 && diff >= -PRIO_HIGH && diff <= PRIO_HIGH;
        do_syscall(1, (uint64_t) "priority ratio ok=0x", (uint64_t) ratio_ok, 0);
        do_syscall(1, (uint64_t) "joined thread state=0x", gt_thread_query(low, GT_THREAD_STATE), 0);
    } else if (trigger_value == 42) {
        // trigger 42 (ring3aio): async I/O + completion queues, and the
        // three ways to read a pipe (Faza I point 7, syscalls 114-118).
        gt_aio_completion c;
        int cq = gt_cq_create();
        int pr = gt_pipe_open(0, 0);  // well-known boot pipe 0, receive end
        int pw = gt_pipe_open(0, 1);  // ... and its send end
        do_syscall(1, (uint64_t) "aio: handles ok=0x", (uint64_t) (cq >= 0 && pr >= 0 && pw >= 0), 0);

        // 1. A real async pipe read: submitted on an EMPTY pipe, so it
        // cannot have completed before the write below - poll must say 0.
        char abuf[32];
        bool submitted = gt_pipe_read_async(pr, abuf, 31, cq, 0xA1);
        int early = gt_cq_poll(cq, &c);
        do_syscall(1, (uint64_t) "aio: pipe read submitted=0x", (uint64_t) submitted, 0);
        do_syscall(1, (uint64_t) "aio: poll before data=0x", (uint64_t) early, 0);
        gt_pipe_write(pw, (const uint8_t*) "hello aio", 9);
        int got = gt_cq_wait(cq, &c);
        abuf[c.result > 0 ? c.result : 0] = 0;
        do_syscall(1, (uint64_t) "aio: wait got=0x", (uint64_t) got, 0);
        do_syscall(1, (uint64_t) "aio: tag=0x", c.tag, 0);
        do_syscall(1, (uint64_t) "aio: result=0x", (uint64_t) c.result, 0);
        do_syscall(1, (uint64_t) abuf, 0, 0);
        do_syscall(1, (uint64_t) "aio: wait with nothing in flight=0x", (uint64_t) (int64_t) gt_cq_wait(cq, &c), 0);

        // 2. Non-blocking vs synchronous pipe reads. The thread blocks in
        // pipe_read_wait() until the main thread writes 40 ticks later.
        uint8_t nbuf[8];
        do_syscall(1, (uint64_t) "aio: non-blocking read on empty pipe=0x", (uint64_t) gt_pipe_read(pr, nbuf, 8), 0);
        g_aio_sync_pipe = pr;
        uint64_t start = gt_get_ticks();
        int t = gt_thread_create((uint64_t) &aio_sync_reader_entry);
        int timer = gt_timer_create(40);
        gt_timer_wait(timer);
        gt_pipe_write(pw, (const uint8_t*) "sync", 4);
        gt_thread_join(t);
        gt_handle_close(t);
        gt_handle_close(timer);
        do_syscall(1, (uint64_t) "aio: sync read n=0x", (uint64_t) g_aio_sync_n, 0);
        do_syscall(1, (uint64_t) (const char*) g_aio_sync_buf, 0, 0);
        do_syscall(1, (uint64_t) "aio: sync read blocked >= 40 ticks=0x", (uint64_t) (g_aio_sync_done_tick - start >= 40), 0);

        // 3. Async file read and write.
        int fw = gt_file_open("/system/aio.txt", 1);
        gt_file_write(fw, (const uint8_t*) "async file data!", 16);
        gt_file_close(fw);
        int fr = gt_file_open("/system/aio.txt", 0);
        char fbuf[64];
        gt_file_read_async(fr, fbuf, 63, cq, 0xB1);
        gt_cq_wait(cq, &c);
        fbuf[c.result > 0 ? c.result : 0] = 0;
        do_syscall(1, (uint64_t) "aio: file read tag=0x", c.tag, 0);
        do_syscall(1, (uint64_t) "aio: file read result=0x", (uint64_t) c.result, 0);
        do_syscall(1, (uint64_t) fbuf, 0, 0);

        int fw2 = gt_file_open("/system/aiow.txt", 1);
        char wbuf[16] = "written async";
        gt_file_write_async(fw2, wbuf, 13, cq, 0xC1);
        wbuf[0] = 'X';  // the data was copied at submit time - must not matter
        gt_cq_wait(cq, &c);
        do_syscall(1, (uint64_t) "aio: file write tag=0x", c.tag, 0);
        do_syscall(1, (uint64_t) "aio: file write result=0x", (uint64_t) c.result, 0);
        gt_file_close(fw2);
        int fr2 = gt_file_open("/system/aiow.txt", 0);
        int n2 = gt_file_read(fr2, (uint8_t*) fbuf, 63);
        gt_file_close(fr2);
        fbuf[n2 > 0 ? n2 : 0] = 0;
        do_syscall(1, (uint64_t) "aio: written file reads back: ", 0, 0);
        do_syscall(1, (uint64_t) fbuf, 0, 0);

        // 4. Rights and queue depth: 8 in flight max, a 9th is refused.
        bool wrong_rights = !gt_file_write_async(fr, wbuf, 4, cq, 0xD1)
            && !gt_pipe_read_async(pw, abuf, 4, cq, 0xD2);
        do_syscall(1, (uint64_t) "aio: wrong-rights submits rejected=0x", (uint64_t) wrong_rights, 0);
        int accepted = 0;
        uint64_t tag = 1;
        while (tag <= 9) {
            if (gt_file_read_async(fr, fbuf, 8, cq, tag)) {
                accepted = accepted + 1;
            }
            tag = tag + 1;
        }
        uint64_t tag_sum = 0;
        int reaped = 0;
        while (gt_cq_wait(cq, &c) == 1) {
            tag_sum = tag_sum + c.tag;
            reaped = reaped + 1;
        }
        do_syscall(1, (uint64_t) "aio: accepted of 9=0x", (uint64_t) accepted, 0);
        do_syscall(1, (uint64_t) "aio: reaped=0x", (uint64_t) reaped, 0);
        do_syscall(1, (uint64_t) "aio: tag sum (1..8 = 0x24)=0x", tag_sum, 0);
        gt_file_close(fr);

        do_syscall(1, (uint64_t) "aio: close queue ok=0x", (uint64_t) gt_handle_close(cq), 0);
        do_syscall(1, (uint64_t) "aio: poll after close=0x", (uint64_t) (int64_t) gt_cq_poll(cq, &c), 0);
    } else if (trigger_value == 46) {
        int cpus = gt_cpu_count();
        do_syscall(1, (uint64_t) "smp: cpus online=0x", (uint64_t) cpus, 0);
        do_syscall(1, (uint64_t) "smp: affinity 0 refused=0x", (uint64_t) !gt_thread_set_affinity(GT_THREAD_SELF, 0), 0);
        do_syscall(1, (uint64_t) "smp: offline-only mask refused=0x",
                   (uint64_t) !gt_thread_set_affinity(GT_THREAD_SELF, 1u << 20), 0);
        if (cpus >= SMP_WORKERS + 1) {
            // Same work twice: all three workers squeezed onto CPU 1, then
            // one each on CPUs 1-3. With real parallel CPUs the second run
            // is up to ~3x faster.
            uint32_t packed[SMP_WORKERS];
            uint32_t spread[SMP_WORKERS];
            int k = 0;
            while (k < SMP_WORKERS) {
                packed[k] = 1u << 1;
                spread[k] = 1u << (k + 1);
                k = k + 1;
            }
            gt_thread_set_affinity(GT_THREAD_SELF, 1u << 0);
            uint64_t packed_work = smp_run_phase(packed);
            uint64_t packed_cpu = g_smp_cpu_ticks * 10 / (g_smp_wall_ticks ? g_smp_wall_ticks : 1);
            bool packed_ok = true;
            int w = 0;
            while (w < SMP_WORKERS) {
                packed_ok = packed_ok && g_smp_cpu_lo[w] == 1 && g_smp_cpu_hi[w] == 1;
                w = w + 1;
            }
            uint64_t spread_work = smp_run_phase(spread);
            uint64_t spread_cpu = g_smp_cpu_ticks * 10 / (g_smp_wall_ticks ? g_smp_wall_ticks : 1);
            uint64_t spread_cpus_seen = 0;
            bool spread_ok = true;
            w = 0;
            while (w < SMP_WORKERS) {
                // Worker ids are claimed in start order: worker w pinned
                // itself to spread[w] = CPU w + 1.
                spread_ok = spread_ok && g_smp_cpu_lo[w] == w + 1 && g_smp_cpu_hi[w] == w + 1;
                spread_cpus_seen = spread_cpus_seen | (1u << (g_smp_cpu_lo[w] & 31));
                w = w + 1;
            }
            do_syscall(1, (uint64_t) "smp: packed on CPU1 only=0x", (uint64_t) packed_ok, 0);
            do_syscall(1, (uint64_t) "smp: spread each on own CPU=0x", (uint64_t) spread_ok, 0);
            do_syscall(1, (uint64_t) "smp: spread CPUs seen mask=0x", spread_cpus_seen, 0);
            // Same wall time, so total work done is the throughput.
            do_syscall(1, (uint64_t) "smp: speedup x10=0x", packed_work ? spread_work * 10 / packed_work : 0, 0);
            // Workers' CPU time / wall time = CPUs they really had at once.
            do_syscall(1, (uint64_t) "smp: packed CPUs in use x10=0x", packed_cpu, 0);
            do_syscall(1, (uint64_t) "smp: spread CPUs in use x10=0x", spread_cpu, 0);

            int m = gt_thread_create((uint64_t) &smp_migrate_entry);
            gt_thread_join(m);
            do_syscall(1, (uint64_t) "smp: migrate thread affinity after=0x", gt_thread_query(m, GT_THREAD_AFFINITY), 0);
            gt_handle_close(m);
            do_syscall(1, (uint64_t) "smp: migrate before=0x", (uint64_t) g_smp_migrate_before, 0);
            do_syscall(1, (uint64_t) "smp: migrate after=0x", (uint64_t) g_smp_migrate_after, 0);

            // TLB shootdown: the reader on CPU 2 has the page's
            // translation cached. Pause it (it stops touching the page,
            // the TLB entry stays), unmap the page and map a different
            // frame at the same address from CPU 1, resume it. Without a
            // cross-CPU flush it would read the old, freed frame (0x1111).
            uint64_t page = gt_mem_map(4096, GT_MEM_READ | GT_MEM_WRITE);
            *(volatile uint64_t*) page = 0x1111;
            g_smp_tlb_page = page;
            g_smp_tlb_stop = false;
            g_smp_tlb_seen = 0;
            g_smp_tlb_go = true;
            gt_thread_set_affinity(GT_THREAD_SELF, 1u << 1);
            int reader = gt_thread_create((uint64_t) &smp_tlb_reader_entry);
            uint64_t wait_start = gt_get_ticks();
            while (g_smp_tlb_seen != 0x1111 && gt_get_ticks() - wait_start < 200) {
            }
            g_smp_tlb_paused = false;
            g_smp_tlb_go = false;
            while (!g_smp_tlb_paused && gt_get_ticks() - wait_start < 400) {
            }
            gt_mem_unmap(page, 4096);
            uint64_t again = gt_mem_map(4096, GT_MEM_READ | GT_MEM_WRITE);
            *(volatile uint64_t*) again = 0x2222;
            g_smp_tlb_go = true;
            uint64_t start = gt_get_ticks();
            while (g_smp_tlb_seen != 0x2222 && gt_get_ticks() - start < 200) {
            }
            g_smp_tlb_stop = true;
            gt_thread_join(reader);
            gt_handle_close(reader);
            do_syscall(1, (uint64_t) "smp: remapped at same address=0x", (uint64_t) (again == page), 0);
            do_syscall(1, (uint64_t) "smp: reader on CPU2 sees new page (0x2222)=0x", g_smp_tlb_seen, 0);
            gt_mem_unmap(again, 4096);
            gt_thread_set_affinity(GT_THREAD_SELF, GT_CPU_ANY);


        }
        // Teardown across CPUs: a forked child whose second thread
        // spins on CPU 3 exits - the kernel must get CPU 3 off the
        // dying address space before freeing it. Every round must give
        // back exactly the frames it took.
        int round = 0;
        while (round < 3) {
            uint32_t total_frames;
            uint32_t free_before;
            uint32_t free_after;
            uint32_t file_count;
            gt_sys_info(&total_frames, &free_before, &file_count);
            uint64_t child = do_syscall(95, 0, 0, 0);  // fork
            if (child == 0) {
                gt_thread_create((uint64_t) &smp_spin_entry);
                gt_sleep_ticks(20);
                do_syscall(12, 0, 0, 0);  // exit: kills the spinner on CPU 3 as well
            }
            int handle = gt_process_open((int) child, RIGHT_QUERY);
            bool waited = gt_process_wait(handle);
            gt_handle_close(handle);
            gt_sleep_ticks(5);
            gt_sys_info(&total_frames, &free_after, &file_count);
            do_syscall(1, (uint64_t) "smp: cross-CPU exit waited=0x", (uint64_t) waited, 0);
            do_syscall(1, (uint64_t) "smp: cross-CPU exit frame delta=0x", (uint64_t) (int64_t) (free_before - free_after), 0);
            round = round + 1;
        }
    } else if (trigger_value == 45) {
        // trigger 45 (ring3services): the init-started system services
        // over named ports (proc/ipc/port/port.h, Faza I point 11).
        int before = gt_log_count();
        int seq = gt_log("ring3services: hello log");
        int after = gt_log_count();
        char line[LOG_LINE_MAX + 16];
        int line_len = gt_log_read((uint32_t) seq, line, sizeof(line) - 1);
        if (line_len < 0) {
            line_len = 0;
        }
        line[line_len] = '\0';
        do_syscall(1, (uint64_t) "svc: log count before=0x", (uint64_t) (int64_t) before, 0);
        do_syscall(1, (uint64_t) "svc: log write seq=0x", (uint64_t) (int64_t) seq, 0);
        do_syscall(1, (uint64_t) "svc: log count after=0x", (uint64_t) (int64_t) after, 0);
        do_syscall(1, (uint64_t) "svc: log readback:", 0, 0);
        gt_debug_print(line, 0);

        uint8_t h = 0, mi = 0, s = 0, d = 0, mo = 0;
        uint16_t y = 0;
        bool time_ok = gt_get_time(&h, &mi, &s);
        bool date_ok = gt_get_date(&d, &mo, &y);
        do_syscall(1, (uint64_t) "svc: time ok=0x", (uint64_t) time_ok, 0);
        do_syscall(1, (uint64_t) "svc: hh:mm:ss=0x", ((uint64_t) h << 16) | ((uint64_t) mi << 8) | s, 0);
        do_syscall(1, (uint64_t) "svc: date ok=0x", (uint64_t) date_ok, 0);
        do_syscall(1, (uint64_t) "svc: yyyy/mm/dd=0x", ((uint64_t) y << 16) | ((uint64_t) mo << 8) | d, 0);
        int time_port = gt_port_connect("time");
        uint8_t op = TIME_OP_UPTIME;
        uint64_t up1 = 0, up2 = 0;
        int up_len = gt_port_call(time_port, &op, 1, &up1, sizeof(up1));
        gt_sleep_ticks(10);
        gt_port_call(time_port, &op, 1, &up2, sizeof(up2));
        do_syscall(1, (uint64_t) "svc: uptime reply len=0x", (uint64_t) (int64_t) up_len, 0);
        do_syscall(1, (uint64_t) "svc: uptime advanced=0x", (uint64_t) (up2 > up1), 0);
        gt_handle_close(time_port);

        // Raw calls so the reply's from_cache flag is visible.
        int net_port = gt_port_connect("net");
        do_syscall(1, (uint64_t) "svc: net connect ok=0x", (uint64_t) (net_port >= 0), 0);
        const char* host = "example.com";
        uint8_t req[1 + NET_HOSTNAME_MAX];
        req[0] = NET_OP_RESOLVE;
        uint32_t hn = 0;
        while (host[hn] != '\0') {
            req[1 + hn] = (uint8_t) host[hn];
            hn = hn + 1;
        }
        gt_resolve_reply r1;
        gt_resolve_reply r2;
        r1.ok = 0;
        r2.ok = 0;
        gt_port_call(net_port, req, 1 + hn, &r1, sizeof(r1));
        gt_port_call(net_port, req, 1 + hn, &r2, sizeof(r2));
        uint32_t ip1 = r1.ip;
        uint32_t ip2 = r2.ip;
        do_syscall(1, (uint64_t) "svc: resolve#1 ok=0x", (uint64_t) r1.ok, 0);
        do_syscall(1, (uint64_t) "svc: resolve#1 from_cache=0x", (uint64_t) r1.from_cache, 0);
        do_syscall(1, (uint64_t) "svc: resolve#1 ip=0x", (uint64_t) ip1, 0);
        do_syscall(1, (uint64_t) "svc: resolve#2 from_cache=0x", (uint64_t) r2.from_cache, 0);
        do_syscall(1, (uint64_t) "svc: same ip=0x", (uint64_t) (ip1 == ip2 && ip1 != 0), 0);
        gt_handle_close(net_port);
        uint32_t bad_ip = 0;
        do_syscall(1, (uint64_t) "svc: resolve bad..name ok=0x", (uint64_t) gt_dns_resolve("bad..name", &bad_ip), 0);

        // Only service-manager-run processes may claim a name.
        int stolen = gt_port_create("log2", 0);
        do_syscall(1, (uint64_t) "svc: port_create from app=0x", (uint64_t) (int64_t) stolen, 0);
        do_syscall(1, (uint64_t) "svc: connect nosuch=0x", (uint64_t) (int64_t) gt_port_connect("nosuch"), 0);
    } else {
        return false;
    }
    return true;
}
