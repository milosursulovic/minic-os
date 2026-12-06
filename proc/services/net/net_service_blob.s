# Wraps the flattened net_service.bin the same way init_blob.s wraps
# its own program.
.intel_syntax noprefix

.global g_net_service_prog_start
.global g_net_service_prog_end

g_net_service_prog_start:
.incbin "../../../build/proc/services/net/net_service.bin"
g_net_service_prog_end:
