# Embeds the system icon set (assets/icons/*.png, 48x48 RGBA - see
# tools/icons/make_icons.sh) into kernel.elf, same .incbin-between-two-
# global-labels convention as kernel/gfx/png/wallpaper_blob.s. Order and
# names match kernel/gfx/icons/icons.h's ICON_* ids.
.intel_syntax noprefix

.global g_icon_terminal_start
.global g_icon_terminal_end
g_icon_terminal_start:
.incbin "../../../assets/icons/terminal.png"
g_icon_terminal_end:

.global g_icon_files_start
.global g_icon_files_end
g_icon_files_start:
.incbin "../../../assets/icons/files.png"
g_icon_files_end:

.global g_icon_settings_start
.global g_icon_settings_end
g_icon_settings_start:
.incbin "../../../assets/icons/settings.png"
g_icon_settings_end:

.global g_icon_devices_start
.global g_icon_devices_end
g_icon_devices_start:
.incbin "../../../assets/icons/devices.png"
g_icon_devices_end:

.global g_icon_services_start
.global g_icon_services_end
g_icon_services_start:
.incbin "../../../assets/icons/services.png"
g_icon_services_end:

.global g_icon_wifi_start
.global g_icon_wifi_end
g_icon_wifi_start:
.incbin "../../../assets/icons/wifi.png"
g_icon_wifi_end:

.global g_icon_editor_start
.global g_icon_editor_end
g_icon_editor_start:
.incbin "../../../assets/icons/editor.png"
g_icon_editor_end:

.global g_icon_calculator_start
.global g_icon_calculator_end
g_icon_calculator_start:
.incbin "../../../assets/icons/calculator.png"
g_icon_calculator_end:

.global g_icon_taskmgr_start
.global g_icon_taskmgr_end
g_icon_taskmgr_start:
.incbin "../../../assets/icons/taskmgr.png"
g_icon_taskmgr_end:

.global g_icon_sysmon_start
.global g_icon_sysmon_end
g_icon_sysmon_start:
.incbin "../../../assets/icons/sysmon.png"
g_icon_sysmon_end:

.global g_icon_folder_start
.global g_icon_folder_end
g_icon_folder_start:
.incbin "../../../assets/icons/folder.png"
g_icon_folder_end:

.global g_icon_file_start
.global g_icon_file_end
g_icon_file_start:
.incbin "../../../assets/icons/file.png"
g_icon_file_end:

.global g_icon_image_start
.global g_icon_image_end
g_icon_image_start:
.incbin "../../../assets/icons/image.png"
g_icon_image_end:

.global g_icon_app_start
.global g_icon_app_end
g_icon_app_start:
.incbin "../../../assets/icons/app.png"
g_icon_app_end:

.global g_icon_power_start
.global g_icon_power_end
g_icon_power_start:
.incbin "../../../assets/icons/power.png"
g_icon_power_end:

.global g_icon_logo_start
.global g_icon_logo_end
g_icon_logo_start:
.incbin "../../../assets/icons/logo.png"
g_icon_logo_end:

.global g_icon_user_start
.global g_icon_user_end
g_icon_user_start:
.incbin "../../../assets/icons/user.png"
g_icon_user_end:

.global g_icon_network_start
.global g_icon_network_end
g_icon_network_start:
.incbin "../../../assets/icons/network.png"
g_icon_network_end:

.global g_icon_archive_start
.global g_icon_archive_end
g_icon_archive_start:
.incbin "../../../assets/icons/archive.png"
g_icon_archive_end:

.global g_icon_software_start
.global g_icon_software_end
g_icon_software_start:
.incbin "../../../assets/icons/software.png"
g_icon_software_end:
.global g_icon_player_start
.global g_icon_player_end
g_icon_player_start:
.incbin "../../../assets/icons/player.png"
g_icon_player_end:
.global g_icon_audio_start
.global g_icon_audio_end
g_icon_audio_start:
.incbin "../../../assets/icons/audio.png"
g_icon_audio_end:
.global g_icon_browser_start
.global g_icon_browser_end
g_icon_browser_start:
.incbin "../../../assets/icons/browser.png"
g_icon_browser_end:
