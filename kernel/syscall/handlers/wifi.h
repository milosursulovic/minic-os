#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Real WiFi syscalls (real-hardware driver arc item 5/5, Phase 8) -
// 101-105, the first free numbers after syscall 100 (window, per
// kernel/syscall/syscall.c's own real numbering, confirmed free this
// session via a repo-wide grep of every existing `num ==` check).
//
// 101 wifi_scan_start() -> handle
// 102 wifi_scan_wait(handle, wifi_network* out_buf, uint32_t max_count) -> count
// 103 wifi_connect_start(const char* ssid, const char* passphrase, uint32_t passphrase_len) -> handle
// 104 wifi_connect_wait(handle) -> wifi_state (see wifi_manager.h)
// 105 wifi_status(char* ssid_out, uint32_t max_len) -> wifi_state (plain poll, no handle)
bool syscall_wifi(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
