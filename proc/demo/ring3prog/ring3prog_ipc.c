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
static volatile u64 g_aio_sync_done_tick;
static u8 g_aio_sync_buf[16];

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
bool run_trigger_ipc(u64 trigger_value) {
    if (trigger_value == 19) {
        // trigger 19 (ring3shm): real frame-backed SharedMemory
        // (proc/ipc/shared_memory/shared_memory.h) - the same physical
        // frames mapped at two different virtual addresses in this
        // process, plus (structurally) into a freshly-spawned child's
        // address space.
        int shm_handle = gt_shm_create(8192);
        do_syscall(1, (u64) "shm_create() handle=0x", (u64) shm_handle, 0);

        u64 vaddr1 = 0x80300000;
        u64 vaddr2 = 0x80400000;
        bool mapped1 = gt_shm_map(shm_handle, vaddr1);
        do_syscall(1, (u64) "shm_map(vaddr1) ok=0x", (u64) mapped1, 0);

        u8* through1 = (u8*) vaddr1;
        const char* pattern = "shared memory works";
        int i = 0;
        while (pattern[i] != '\0') {
            through1[i] = (u8) pattern[i];
            i = i + 1;
        }
        through1[i] = 0;

        bool mapped2 = gt_shm_map(shm_handle, vaddr2);
        do_syscall(1, (u64) "shm_map(vaddr2) ok=0x", (u64) mapped2, 0);
        u8* through2 = (u8*) vaddr2;
        do_syscall(1, (u64) "read through vaddr2: ", 0, 0);
        do_syscall(1, (u64) through2, 0, 0);

        process child_image;
        child_image.path = "/system/testprog.bin";
        u64 child_task_index = process_spawn(&child_image, RING3PROG_LOAD_VADDR, RING3PROG_STACK_VADDR);
        bool mapped_into_child = gt_shm_map_into(shm_handle, child_task_index, vaddr1);
        do_syscall(1, (u64) "shm_map_into(child) ok=0x", (u64) mapped_into_child, 0);
    } else if (trigger_value == 20) {
        // trigger 20 (ring3tcpserver): a real generic Socket object
        // (proc/ipc/socket/socket.h) - genuine TCP server listen/accept
        // over kernel/net/tcp/tcp.c's real server-side handshake, echoed
        // back to whatever real external client connects (see the
        // kernel-qemu-test hostfwd verification for this trigger).
        int listen_handle = gt_socket_listen(9000);
        do_syscall(1, (u64) "socket_listen(9000) handle=0x", (u64) listen_handle, 0);

        int conn_handle = gt_socket_accept(listen_handle);
        do_syscall(1, (u64) "socket_accept() handle=0x", (u64) conn_handle, 0);

        if (conn_handle >= 0) {
            int round = 0;
            while (round < 3) {
                u8 buf[128];
                int n = gt_socket_receive(conn_handle, buf, 127);
                if (n <= 0) {
                    do_syscall(1, (u64) "socket_receive() n=0x", (u64) n, 0);
                    round = 3;  // stop - client done or timed out
                } else {
                    buf[n] = 0;
                    do_syscall(1, (u64) "socket_receive() n=0x", (u64) n, 0);
                    do_syscall(1, (u64) &buf[0], 0, 0);
                    gt_socket_send(conn_handle, buf, (u16) n);  // echo back
                    round = round + 1;
                }
            }
            gt_socket_close(conn_handle);
        }
    } else if (trigger_value == 23) {
        // trigger 23 (ring3thread): real Thread object (syscalls 71-73,
        // kernel/sched/task.c's thread_join()) - a second task sharing
        // THIS process's own address space, not a whole new process.
        do_syscall(1, (u64) "counter before create=0x", g_thread_counter, 0);

        int thread_handle = gt_thread_create((u64) &thread_counter_entry);
        do_syscall(1, (u64) "gt_thread_create() handle=0x", (u64) thread_handle, 0);

        // Real race window, deliberately printed (not asserted) - the
        // spawned thread may or may not have run yet by this exact point,
        // same as any real concurrent scheduler. The join below is the
        // real synchronization point, not this line.
        do_syscall(1, (u64) "counter right after create=0x", g_thread_counter, 0);

        gt_thread_join(thread_handle);
        do_syscall(1, (u64) "counter after join=0x", g_thread_counter, 0);
    } else if (trigger_value == 24) {
        // trigger 24 (ring3sync): real Event/Mutex/Timer objects
        // (syscalls 74-82), built on trigger 23's own Thread object.
        g_sync_mutex_handle = gt_mutex_create();
        int t1 = gt_thread_create((u64) &sync_counter_entry);
        int t2 = gt_thread_create((u64) &sync_counter_entry);
        gt_thread_join(t1);
        gt_thread_join(t2);
        do_syscall(1, (u64) "mutex protected_counter=0x", g_protected_counter, 0);
        do_syscall(1, (u64) "mutex unprotected_counter=0x", g_unprotected_counter, 0);

        g_sync_event_handle = gt_event_create();
        g_event_work_done = false;
        int t3 = gt_thread_create((u64) &event_signal_entry);
        gt_event_wait(g_sync_event_handle);
        do_syscall(1, (u64) "event work_done after wait=0x", (u64) g_event_work_done, 0);
        gt_thread_join(t3);

        int timer_handle = gt_timer_create(50);
        u64 ticks_before = gt_get_ticks();
        gt_timer_wait(timer_handle);
        u64 ticks_after = gt_get_ticks();
        do_syscall(1, (u64) "timer ticks_before=0x", ticks_before, 0);
        do_syscall(1, (u64) "timer ticks_after=0x", ticks_after, 0);
        do_syscall(1, (u64) "timer elapsed=0x", ticks_after - ticks_before, 0);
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
        do_syscall(1, (u64) "shm_handle=0x", (u64) shm_handle, 0);
        do_syscall(1, (u64) "event_handle=0x", (u64) event_handle, 0);
        do_syscall(1, (u64) "mutex_handle=0x", (u64) mutex_handle, 0);

        process child_image;
        child_image.path = "/system/testprog.bin";
        u64 child_task_index = process_spawn(&child_image, RING3PROG_LOAD_VADDR, RING3PROG_STACK_VADDR);
        do_syscall(1, (u64) "shmsync child_task_index=0x", child_task_index, 0);

        // Granted atomically - see syscall 84's own comment for why three
        // separate grant calls would leave a real, ring3-observable
        // partial-grant window. Lands deterministically at handle 1/2/3
        // (handle 0 = self, always granted first by spawn_process()) -
        // the child's own pre-check at the very top of _start() (before
        // it ever reaches its own file_write()) relies on this.
        bool granted = gt_handle_grant3((int) shm_handle, (int) event_handle, (int) mutex_handle, child_task_index);
        do_syscall(1, (u64) "granted child handles ok=0x", (u64) granted, 0);

        // Real synchronization point - blocks until the child has
        // actually written and signaled, not a fixed delay.
        gt_event_wait(event_handle);
        do_syscall(1, (u64) "parent observed child signal", 0, 0);

        bool mapped = gt_shm_map(shm_handle, SHM_SYNC_VADDR);
        do_syscall(1, (u64) "parent shm_map ok=0x", (u64) mapped, 0);
        do_syscall(1, (u64) "parent read from child: ", 0, 0);
        do_syscall(1, (u64) SHM_SYNC_VADDR, 0, 0);
    } else if (trigger_value == 27) {
        // trigger 27 (ring3msg) - Faza I point 8 item 4: a real
        // structured Channel payload, beyond one raw u64. channel_receive_full()
        // above already read the WHOLE message (trigger value + extra
        // payload) in one shot - g_msg_extra_len/g_msg_buf[8..] hold the
        // structured part the shell's ring3msg command appended after
        // the trigger value.
        char buf[RING3_MSG_BUF_MAX];
        u32 i = 0;
        while (i < g_msg_extra_len) {
            buf[i] = (char) g_msg_buf[8 + i];
            i = i + 1;
        }
        buf[g_msg_extra_len] = '\0';
        do_syscall(1, (u64) "ring3msg extra_len=0x", (u64) g_msg_extra_len, 0);
        do_syscall(1, (u64) "ring3msg payload: ", 0, 0);
        do_syscall(1, (u64) &buf[0], 0, 0);
    } else if (trigger_value == 28) {
        // trigger 28 (ring3objs) - Faza I point 2 item 5: real Directory/
        // Device object types, handle+rights gated (syscalls 87-92)
        // instead of the older raw dir_path+index (syscall 37) / raw
        // device index (syscall 64).
        int dir_handle = gt_directory_open("/system");
        do_syscall(1, (u64) "dir_handle=0x", (u64) dir_handle, 0);
        char entry_name[64];
        u32 entry_size;
        bool entry_is_dir;
        while (gt_directory_read_next(dir_handle, &entry_name[0], &entry_size, &entry_is_dir)) {
            do_syscall(1, (u64) "  entry: ", 0, 0);
            do_syscall(1, (u64) &entry_name[0], 0, 0);
            do_syscall(1, (u64) "    size=0x", (u64) entry_size, 0);
            do_syscall(1, (u64) "    is_dir=0x", (u64) entry_is_dir, 0);
        }
        gt_directory_close(dir_handle);
        do_syscall(1, (u64) "directory listing done", 0, 0);

        int device_handle = gt_device_open(0);
        do_syscall(1, (u64) "device_handle=0x", (u64) device_handle, 0);
        char device_name[32];
        int device_category;
        u32 device_info;
        bool queried = gt_device_query(device_handle, &device_name[0], &device_category, &device_info);
        do_syscall(1, (u64) "device_query ok=0x", (u64) queried, 0);
        do_syscall(1, (u64) "device name: ", 0, 0);
        do_syscall(1, (u64) &device_name[0], 0, 0);
        do_syscall(1, (u64) "device category=0x", (u64) device_category, 0);
        do_syscall(1, (u64) "device info=0x", (u64) device_info, 0);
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
        do_syscall(1, (u64) "self priority=0x", gt_thread_query(GT_THREAD_SELF, GT_THREAD_PRIORITY), 0);
        do_syscall(1, (u64) "set priority 0 rejected=0x", (u64) !gt_thread_set_priority(GT_THREAD_SELF, 0), 0);
        do_syscall(1, (u64) "set priority 9 rejected=0x", (u64) !gt_thread_set_priority(GT_THREAD_SELF, 9), 0);

        g_prio_stop = false;
        int low = gt_thread_create((u64) &prio_spin_entry);
        int high = gt_thread_create((u64) &prio_spin_entry);
        bool set_low = gt_thread_set_priority(low, 1);
        bool set_high = gt_thread_set_priority(high, PRIO_HIGH);
        do_syscall(1, (u64) "set low/high ok=0x", (u64) (set_low && set_high), 0);
        do_syscall(1, (u64) "high priority readback=0x", gt_thread_query(high, GT_THREAD_PRIORITY), 0);

        u64 low_start = gt_thread_query(low, GT_THREAD_TICKS_RUN);
        u64 high_start = gt_thread_query(high, GT_THREAD_TICKS_RUN);
        int timer_handle = gt_timer_create(300);
        gt_timer_wait(timer_handle);
        u64 low_ticks = gt_thread_query(low, GT_THREAD_TICKS_RUN) - low_start;
        u64 high_ticks = gt_thread_query(high, GT_THREAD_TICKS_RUN) - high_start;
        g_prio_stop = true;
        gt_thread_join(low);
        gt_thread_join(high);

        do_syscall(1, (u64) "low ticks=0x", low_ticks, 0);
        do_syscall(1, (u64) "high ticks=0x", high_ticks, 0);
        i64 diff = (i64) high_ticks - (i64) (PRIO_HIGH * low_ticks);
        bool ratio_ok = low_ticks > 0 && diff >= -PRIO_HIGH && diff <= PRIO_HIGH;
        do_syscall(1, (u64) "priority ratio ok=0x", (u64) ratio_ok, 0);
        do_syscall(1, (u64) "joined thread state=0x", gt_thread_query(low, GT_THREAD_STATE), 0);
    } else if (trigger_value == 42) {
        // trigger 42 (ring3aio): async I/O + completion queues, and the
        // three ways to read a pipe (Faza I point 7, syscalls 114-118).
        gt_aio_completion c;
        int cq = gt_cq_create();
        int pr = gt_pipe_open(0, 0);  // well-known boot pipe 0, receive end
        int pw = gt_pipe_open(0, 1);  // ... and its send end
        do_syscall(1, (u64) "aio: handles ok=0x", (u64) (cq >= 0 && pr >= 0 && pw >= 0), 0);

        // 1. A real async pipe read: submitted on an EMPTY pipe, so it
        // cannot have completed before the write below - poll must say 0.
        char abuf[32];
        bool submitted = gt_pipe_read_async(pr, abuf, 31, cq, 0xA1);
        int early = gt_cq_poll(cq, &c);
        do_syscall(1, (u64) "aio: pipe read submitted=0x", (u64) submitted, 0);
        do_syscall(1, (u64) "aio: poll before data=0x", (u64) early, 0);
        gt_pipe_write(pw, (const u8*) "hello aio", 9);
        int got = gt_cq_wait(cq, &c);
        abuf[c.result > 0 ? c.result : 0] = 0;
        do_syscall(1, (u64) "aio: wait got=0x", (u64) got, 0);
        do_syscall(1, (u64) "aio: tag=0x", c.tag, 0);
        do_syscall(1, (u64) "aio: result=0x", (u64) c.result, 0);
        do_syscall(1, (u64) abuf, 0, 0);
        do_syscall(1, (u64) "aio: wait with nothing in flight=0x", (u64) (i64) gt_cq_wait(cq, &c), 0);

        // 2. Non-blocking vs synchronous pipe reads. The thread blocks in
        // pipe_read_wait() until the main thread writes 40 ticks later.
        u8 nbuf[8];
        do_syscall(1, (u64) "aio: non-blocking read on empty pipe=0x", (u64) gt_pipe_read(pr, nbuf, 8), 0);
        g_aio_sync_pipe = pr;
        u64 start = gt_get_ticks();
        int t = gt_thread_create((u64) &aio_sync_reader_entry);
        int timer = gt_timer_create(40);
        gt_timer_wait(timer);
        gt_pipe_write(pw, (const u8*) "sync", 4);
        gt_thread_join(t);
        gt_handle_close(t);
        gt_handle_close(timer);
        do_syscall(1, (u64) "aio: sync read n=0x", (u64) g_aio_sync_n, 0);
        do_syscall(1, (u64) (const char*) g_aio_sync_buf, 0, 0);
        do_syscall(1, (u64) "aio: sync read blocked >= 40 ticks=0x", (u64) (g_aio_sync_done_tick - start >= 40), 0);

        // 3. Async file read and write.
        int fw = gt_file_open("/system/aio.txt", 1);
        gt_file_write(fw, (const u8*) "async file data!", 16);
        gt_file_close(fw);
        int fr = gt_file_open("/system/aio.txt", 0);
        char fbuf[64];
        gt_file_read_async(fr, fbuf, 63, cq, 0xB1);
        gt_cq_wait(cq, &c);
        fbuf[c.result > 0 ? c.result : 0] = 0;
        do_syscall(1, (u64) "aio: file read tag=0x", c.tag, 0);
        do_syscall(1, (u64) "aio: file read result=0x", (u64) c.result, 0);
        do_syscall(1, (u64) fbuf, 0, 0);

        int fw2 = gt_file_open("/system/aiow.txt", 1);
        char wbuf[16] = "written async";
        gt_file_write_async(fw2, wbuf, 13, cq, 0xC1);
        wbuf[0] = 'X';  // the data was copied at submit time - must not matter
        gt_cq_wait(cq, &c);
        do_syscall(1, (u64) "aio: file write tag=0x", c.tag, 0);
        do_syscall(1, (u64) "aio: file write result=0x", (u64) c.result, 0);
        gt_file_close(fw2);
        int fr2 = gt_file_open("/system/aiow.txt", 0);
        int n2 = gt_file_read(fr2, (u8*) fbuf, 63);
        gt_file_close(fr2);
        fbuf[n2 > 0 ? n2 : 0] = 0;
        do_syscall(1, (u64) "aio: written file reads back: ", 0, 0);
        do_syscall(1, (u64) fbuf, 0, 0);

        // 4. Rights and queue depth: 8 in flight max, a 9th is refused.
        bool wrong_rights = !gt_file_write_async(fr, wbuf, 4, cq, 0xD1)
            && !gt_pipe_read_async(pw, abuf, 4, cq, 0xD2);
        do_syscall(1, (u64) "aio: wrong-rights submits rejected=0x", (u64) wrong_rights, 0);
        int accepted = 0;
        u64 tag = 1;
        while (tag <= 9) {
            if (gt_file_read_async(fr, fbuf, 8, cq, tag)) {
                accepted = accepted + 1;
            }
            tag = tag + 1;
        }
        u64 tag_sum = 0;
        int reaped = 0;
        while (gt_cq_wait(cq, &c) == 1) {
            tag_sum = tag_sum + c.tag;
            reaped = reaped + 1;
        }
        do_syscall(1, (u64) "aio: accepted of 9=0x", (u64) accepted, 0);
        do_syscall(1, (u64) "aio: reaped=0x", (u64) reaped, 0);
        do_syscall(1, (u64) "aio: tag sum (1..8 = 0x24)=0x", tag_sum, 0);
        gt_file_close(fr);

        do_syscall(1, (u64) "aio: close queue ok=0x", (u64) gt_handle_close(cq), 0);
        do_syscall(1, (u64) "aio: poll after close=0x", (u64) (i64) gt_cq_poll(cq, &c), 0);
    } else if (trigger_value == 45) {
        // trigger 45 (ring3services): the init-started system services
        // over named ports (proc/ipc/port/port.h, Faza I point 11).
        int before = gt_log_count();
        int seq = gt_log("ring3services: hello log");
        int after = gt_log_count();
        char line[LOG_LINE_MAX + 16];
        int line_len = gt_log_read((u32) seq, line, sizeof(line) - 1);
        if (line_len < 0) {
            line_len = 0;
        }
        line[line_len] = '\0';
        do_syscall(1, (u64) "svc: log count before=0x", (u64) (i64) before, 0);
        do_syscall(1, (u64) "svc: log write seq=0x", (u64) (i64) seq, 0);
        do_syscall(1, (u64) "svc: log count after=0x", (u64) (i64) after, 0);
        do_syscall(1, (u64) "svc: log readback:", 0, 0);
        gt_debug_print(line, 0);

        u8 h = 0, mi = 0, s = 0, d = 0, mo = 0;
        u16 y = 0;
        bool time_ok = gt_get_time(&h, &mi, &s);
        bool date_ok = gt_get_date(&d, &mo, &y);
        do_syscall(1, (u64) "svc: time ok=0x", (u64) time_ok, 0);
        do_syscall(1, (u64) "svc: hh:mm:ss=0x", ((u64) h << 16) | ((u64) mi << 8) | s, 0);
        do_syscall(1, (u64) "svc: date ok=0x", (u64) date_ok, 0);
        do_syscall(1, (u64) "svc: yyyy/mm/dd=0x", ((u64) y << 16) | ((u64) mo << 8) | d, 0);
        int time_port = gt_port_connect("time");
        u8 op = TIME_OP_UPTIME;
        u64 up1 = 0, up2 = 0;
        int up_len = gt_port_call(time_port, &op, 1, &up1, sizeof(up1));
        gt_sleep_ticks(10);
        gt_port_call(time_port, &op, 1, &up2, sizeof(up2));
        do_syscall(1, (u64) "svc: uptime reply len=0x", (u64) (i64) up_len, 0);
        do_syscall(1, (u64) "svc: uptime advanced=0x", (u64) (up2 > up1), 0);
        gt_handle_close(time_port);

        // Raw calls so the reply's from_cache flag is visible.
        int net_port = gt_port_connect("net");
        do_syscall(1, (u64) "svc: net connect ok=0x", (u64) (net_port >= 0), 0);
        const char* host = "example.com";
        u8 req[1 + NET_HOSTNAME_MAX];
        req[0] = NET_OP_RESOLVE;
        u32 hn = 0;
        while (host[hn] != '\0') {
            req[1 + hn] = (u8) host[hn];
            hn = hn + 1;
        }
        gt_resolve_reply r1;
        gt_resolve_reply r2;
        r1.ok = 0;
        r2.ok = 0;
        gt_port_call(net_port, req, 1 + hn, &r1, sizeof(r1));
        gt_port_call(net_port, req, 1 + hn, &r2, sizeof(r2));
        u32 ip1 = r1.ip;
        u32 ip2 = r2.ip;
        do_syscall(1, (u64) "svc: resolve#1 ok=0x", (u64) r1.ok, 0);
        do_syscall(1, (u64) "svc: resolve#1 from_cache=0x", (u64) r1.from_cache, 0);
        do_syscall(1, (u64) "svc: resolve#1 ip=0x", (u64) ip1, 0);
        do_syscall(1, (u64) "svc: resolve#2 from_cache=0x", (u64) r2.from_cache, 0);
        do_syscall(1, (u64) "svc: same ip=0x", (u64) (ip1 == ip2 && ip1 != 0), 0);
        gt_handle_close(net_port);
        u32 bad_ip = 0;
        do_syscall(1, (u64) "svc: resolve bad..name ok=0x", (u64) gt_dns_resolve("bad..name", &bad_ip), 0);

        // Only service-manager-run processes may claim a name.
        int stolen = gt_port_create("log2", 0);
        do_syscall(1, (u64) "svc: port_create from app=0x", (u64) (i64) stolen, 0);
        do_syscall(1, (u64) "svc: connect nosuch=0x", (u64) (i64) gt_port_connect("nosuch"), 0);
    } else {
        return false;
    }
    return true;
}
