#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Named service ports (Faza I point 11) - synchronous request/reply
// message passing, the microkernel-style IPC services run on. A service
// creates a port under a well-known name ("log", "time", "net"); any
// process connects by name and gets a SEND handle; a call copies the
// request into the kernel, blocks the caller until the service replies,
// and copies the reply back - each copy runs in the address space it
// belongs to, so neither side ever sees the other's memory.
//
// Only a process the service manager itself runs may create a port
// (kernel/services/service_manager.h's service_owns_process) - otherwise
// any program could squat "net" before the real service starts and
// impersonate it. A port can also gate who may connect: gate_syscall is
// a syscall number the caller's sandbox must allow (e.g. the socket
// syscall for "net"), so a sandboxed app can't reach a capability
// through a service that it couldn't use directly.
//
// Stale handles after a restart fail cleanly instead of reaching a new
// port in the same slot: an object's data_index carries the port's
// generation (slot + PORT_SLOTS * generation).
#define PORT_SLOTS 16
#define PORT_NAME_MAX 24
#define PORT_MSG_MAX 256
#define PORT_CALL_SLOTS 16

typedef struct {
    bool used;
    uint32_t generation;
    char name[PORT_NAME_MAX];
    int owner_process;
    uint32_t gate_syscall;      // 0 = anyone may connect
    volatile bool pending; // at least one QUEUED call - what a receiving server waits on
} port;

#define PORT_CALL_FREE 0
#define PORT_CALL_QUEUED 1  // waiting for the server to receive it
#define PORT_CALL_TAKEN 2   // the server has it, reply not yet sent
#define PORT_CALL_DONE 3    // reply (or failure) delivered, caller not yet woken

typedef struct {
    uint8_t state;
    bool failed;           // server died / port went away before replying
    bool orphaned;         // caller died while TAKEN - the reply just frees the slot
    int port_slot;
    uint32_t port_generation;
    int client_process;
    uint32_t sequence;          // FIFO order among QUEUED calls
    uint32_t id_generation;     // makes a reply's call id single-use
    volatile bool done;    // what the blocked caller waits on
    uint32_t request_len;
    uint8_t request[PORT_MSG_MAX];
    uint32_t reply_len;
    uint8_t reply[PORT_MSG_MAX];
} port_call;

extern port g_ports[PORT_SLOTS];

// Returns the encoded object data_index (slot + generation), or -1.
int port_create(int owner_process, const char* name, uint32_t gate_syscall);
// Encoded data_index of the live port named `name`, or -1 (no such
// port, or the caller's sandbox denies its gate).
int port_lookup(int caller_process, const char* name);
// Decodes an object data_index back to a live slot, or -1 if stale.
int port_resolve(int encoded);
// Synchronous call. Copies request_len bytes from request (caller's own
// memory), blocks, copies up to reply_max reply bytes to reply_out.
// Returns the reply length, or -1 (bad sizes, out of call slots, or the
// service died/went away before replying).
int port_call_sync(int caller_process, int encoded, const uint8_t* request, uint32_t request_len,
                   uint8_t* reply_out, uint32_t reply_max);
// Server side: blocks until a call arrives, copies its request into buf
// (server's own memory). Returns the request length and sets *call_id_out
// and *client_process_out, or -1 (not the owner / stale port).
// nonblocking: return PORT_RECEIVE_EMPTY instead of waiting when no
// call is queued (an app's event loop polls; a service blocks).
#define PORT_RECEIVE_EMPTY (-2)
int port_receive(int caller_process, int encoded, uint8_t* buf, uint32_t max_len, uint32_t* call_id_out,
                 int* client_process_out, bool nonblocking);
bool port_reply(int caller_process, int encoded, uint32_t call_id, const uint8_t* reply, uint32_t reply_len);
// Owner closed its receive handle: unregister + fail every pending call.
void port_destroy(int encoded);
// Process termination: destroys every port it owns, fails its callers'
// pending calls to it, and releases calls it was itself making.
void port_process_exit(int process_index);

#pragma GCC visibility pop
