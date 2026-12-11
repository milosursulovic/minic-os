#pragma once

// The system icon set: PNG assets embedded in kernel.elf (icons_blob.s,
// from assets/icons/ - Papirus app/file icons plus this project's logo),
// decoded on first use and served to apps at any size up to 48 by
// syscall 155 (icon_get). Ids are fixed; proc/gui_toolkit/icons.h
// mirrors them. App ids 0-9 (syscall 41's) are their app's icon.

#include <stdbool.h>
#include <stdint.h>

#include "../image/image.h"

#pragma GCC visibility push(hidden)

#define ICON_TERMINAL 0
#define ICON_FILES 1
#define ICON_SETTINGS 2
#define ICON_DEVICES 3
#define ICON_SERVICES 4
#define ICON_WIFI 5
#define ICON_EDITOR 6
#define ICON_CALCULATOR 7
#define ICON_TASKMGR 8
#define ICON_SYSMON 9
#define ICON_FOLDER 10
#define ICON_FILE 11
#define ICON_IMAGE 12
#define ICON_APP 13
#define ICON_POWER 14
#define ICON_LOGO 15
#define ICON_USER 16
#define ICON_NETWORK 17
#define ICON_ARCHIVE 18
#define ICON_SOFTWARE 19
#define ICON_PLAYER 20
#define ICON_AUDIO 21
#define ICON_BROWSER 22
#define ICON_COUNT 23
#define ICON_SOURCE_SIZE 48

// Writes icon `id` scaled to size x size (1..ICON_SOURCE_SIZE) into out
// as 0xAARRGGBB. False for an unknown id, a bad size, or an asset that
// fails to decode.
bool icon_get(int id, uint32_t size, uint32_t* out);
// The same area-average resampling for any square ARGB image (package
// icons, kernel/pkg/pkg.c).
bool icon_scale(const image* img, uint32_t size, uint32_t* out);

#pragma GCC visibility pop
