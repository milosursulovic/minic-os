# Wraps the flattened log_service.bin the same way init_blob.s wraps
# its own program.
.intel_syntax noprefix

.global g_log_service_prog_start
.global g_log_service_prog_end

g_log_service_prog_start:
.incbin "../../../build/proc/services/log/log_service.bin"
g_log_service_prog_end:
