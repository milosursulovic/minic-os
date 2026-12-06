# Wraps the flattened time_service.bin the same way init_blob.s wraps
# its own program.
.intel_syntax noprefix

.global g_time_service_prog_start
.global g_time_service_prog_end

g_time_service_prog_start:
.incbin "../../../build/proc/services/time/time_service.bin"
g_time_service_prog_end:
