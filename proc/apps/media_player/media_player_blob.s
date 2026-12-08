# Wraps the flattened media_player.bin (the Makefile's APP_RULES template) -
# kernel/syscall/handlers/system.c's gui_app_bounds() (app_id 14) spawns
# it on demand from desktop_shell.c's MENU dropdown.
.intel_syntax noprefix

.global g_media_player_prog_start
.global g_media_player_prog_end

g_media_player_prog_start:
.incbin "../../../build/proc/apps/media_player/media_player.bin"
g_media_player_prog_end:
