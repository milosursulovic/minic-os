#include "net_request.h"
#include "../user_ptr.h"
#include "../../sched/task.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/ipc/net_request/net_request.h"
#include "../../../proc/ipc/net_tcp_request/net_tcp_request.h"

bool syscall_net_request(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    if (num == 20) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        uint32_t packed_ip = (uint32_t) a1;
        uint8_t target_ip[4];
        target_ip[0] = (uint8_t) (packed_ip >> 24);
        target_ip[1] = (uint8_t) (packed_ip >> 16);
        target_ip[2] = (uint8_t) (packed_ip >> 8);
        target_ip[3] = (uint8_t) packed_ip;
        int slot = alloc_net_ping_request(&target_ip[0]);
        if (slot < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = alloc_object(OBJ_NET_PING_REQUEST, slot);
        if (obj_index < 0) {
            free_net_ping_request(slot);
            *result = (uint64_t) -1;
            return true;
        }
        int handle_idx = alloc_handle(caller_process, obj_index, 0);
        if (handle_idx < 0) {
            free_object(obj_index);
            free_net_ping_request(slot);
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) handle_idx;
        return true;
    }
    if (num == 21) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int handle_idx = (int) a1;
        if (handle_idx < 0 || handle_idx >= HANDLES_PER_PROCESS) {
            *result = (uint64_t) -1;
            return true;
        }
        if (!g_handle_tables[caller_process][handle_idx].used) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = g_handle_tables[caller_process][handle_idx].object_index;
        if (g_objects[obj_index].type != OBJ_NET_PING_REQUEST) {
            *result = (uint64_t) -1;
            return true;
        }
        int slot = g_objects[obj_index].data_index;
        if (g_net_ping_requests[slot].is_dns) {
            *result = (uint64_t) -1;  // wrong wait syscall for a DNS-issued handle
            return true;
        }
        net_ping_request_wait(slot);
        bool ok = g_net_ping_requests[slot].ok;
        if (handle_close(caller_process, handle_idx)) {  // the last handle: the request goes
            free_net_ping_request(slot);
            free_object(obj_index);
        }
        *result = (uint64_t) ok;
        return true;
    }
    if (num == 22) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        char* hostname = (char*) a1;
        int slot = alloc_net_dns_request(hostname);
        if (slot < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = alloc_object(OBJ_NET_PING_REQUEST, slot);
        if (obj_index < 0) {
            free_net_ping_request(slot);
            *result = (uint64_t) -1;
            return true;
        }
        int handle_idx = alloc_handle(caller_process, obj_index, 0);
        if (handle_idx < 0) {
            free_object(obj_index);
            free_net_ping_request(slot);
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) handle_idx;
        return true;
    }
    if (num == 23) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int handle_idx = (int) a1;
        if (handle_idx < 0 || handle_idx >= HANDLES_PER_PROCESS) {
            *result = (uint64_t) -1;
            return true;
        }
        if (!g_handle_tables[caller_process][handle_idx].used) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = g_handle_tables[caller_process][handle_idx].object_index;
        if (g_objects[obj_index].type != OBJ_NET_PING_REQUEST) {
            *result = (uint64_t) -1;
            return true;
        }
        int slot = g_objects[obj_index].data_index;
        if (!g_net_ping_requests[slot].is_dns) {
            *result = (uint64_t) -1;  // wrong wait syscall for a ping-issued handle
            return true;
        }
        net_ping_request_wait(slot);
        bool ok = g_net_ping_requests[slot].ok;
        if (ok && user_ptr(a2)) {
            uint8_t* ip_out = (uint8_t*) a2;
            int i = 0;
            while (i < 4) {
                ip_out[i] = g_net_ping_requests[slot].resolved_ip[i];
                i = i + 1;
            }
        }
        if (handle_close(caller_process, handle_idx)) {  // the last handle: the request goes
            free_net_ping_request(slot);
            free_object(obj_index);
        }
        *result = (uint64_t) ok;
        return true;
    }
    if (num == 24) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        uint64_t packed = a1;
        uint16_t target_port = (uint16_t) (packed & 0xFFFF);
        uint32_t packed_ip = (uint32_t) (packed >> 16);
        uint8_t target_ip[4];
        target_ip[0] = (uint8_t) (packed_ip >> 24);
        target_ip[1] = (uint8_t) (packed_ip >> 16);
        target_ip[2] = (uint8_t) (packed_ip >> 8);
        target_ip[3] = (uint8_t) packed_ip;
        if (!user_buf(a2, a3)) {
            *result = (uint64_t) -1;
            return true;
        }
        char* payload = (char*) a2;
        uint16_t payload_len = (uint16_t) a3;
        int slot = alloc_net_tcp_request(&target_ip[0], target_port, payload, payload_len);
        if (slot < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = alloc_object(OBJ_NET_TCP_REQUEST, slot);
        if (obj_index < 0) {
            free_net_tcp_request(slot);
            *result = (uint64_t) -1;
            return true;
        }
        int handle_idx = alloc_handle(caller_process, obj_index, 0);
        if (handle_idx < 0) {
            free_object(obj_index);
            free_net_tcp_request(slot);
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) handle_idx;
        return true;
    }
    if (num == 25) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int handle_idx = (int) a1;
        if (handle_idx < 0 || handle_idx >= HANDLES_PER_PROCESS) {
            *result = (uint64_t) -1;
            return true;
        }
        if (!g_handle_tables[caller_process][handle_idx].used) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = g_handle_tables[caller_process][handle_idx].object_index;
        if (g_objects[obj_index].type != OBJ_NET_TCP_REQUEST) {
            *result = (uint64_t) -1;
            return true;
        }
        int slot = g_objects[obj_index].data_index;
        net_tcp_request_wait(slot);
        bool ok = g_net_tcp_requests[slot].ok;
        uint32_t response_len = g_net_tcp_requests[slot].response_len;
        if (response_len > 0) {
            uint8_t* buf = (uint8_t*) a2;
            uint32_t max_len = user_ptr(a2) ? (uint32_t) a3 : 0;  // a bad buffer gets nothing; the request still completes
            uint32_t n = response_len;
            if (n > max_len) {
                n = max_len;
            }
            uint32_t i = 0;
            while (i < n) {
                buf[i] = g_net_tcp_requests[slot].response[i];
                i = i + 1;
            }
        }
        if (handle_close(caller_process, handle_idx)) {  // the last handle: the request goes
            free_net_tcp_request(slot);
            free_object(obj_index);
        }
        if (!ok) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) response_len;
        return true;
    }
    return false;
}
