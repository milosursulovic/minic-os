#include "device_manager.h"

device_entry g_devices[MAX_DEVICES];
int g_device_count;
int g_device_bus_pci = -1;
int g_device_bus_platform = -1;

static bool name_matches(const char* a, const char* b) {
    int i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) {
            return false;
        }
        i = i + 1;
    }
    return a[i] == b[i];
}

static void copy_bounded(char* dst, const char* src, int cap) {
    int i = 0;
    while (i < cap - 1 && src[i] != '\0') {
        dst[i] = src[i];
        i = i + 1;
    }
    dst[i] = '\0';
}

static int find_existing(const char* name, int category, int parent) {
    int i = 0;
    while (i < MAX_DEVICES) {
        if (g_devices[i].used && g_devices[i].category == category && g_devices[i].parent == parent
            && name_matches(g_devices[i].name, name)) {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

int device_manager_register_child(const char* name, int category, uint32_t info, int parent) {
    if (parent >= MAX_DEVICES || (parent >= 0 && !g_devices[parent].used)) {
        return -1;
    }
    int existing = find_existing(name, category, parent);
    if (existing >= 0) {
        g_devices[existing].info = info;
        return existing;
    }
    int i = 0;
    while (i < MAX_DEVICES) {
        if (!g_devices[i].used) {
            copy_bounded(g_devices[i].name, name, 32);
            g_devices[i].category = category;
            g_devices[i].info = info;
            g_devices[i].parent = parent;
            g_devices[i].driver[0] = '\0';
            g_devices[i].used = true;
            g_device_count = g_device_count + 1;
            return i;
        }
        i = i + 1;
    }
    return -1;
}

void device_manager_init(void) {
    g_device_bus_pci = device_manager_register_child("PCI bus", DEVICE_CATEGORY_BUS, 0, -1);
    g_device_bus_platform = device_manager_register_child("Platform", DEVICE_CATEGORY_BUS, 0, -1);
}

int device_manager_register(const char* name, int category, uint32_t info) {
    int parent = category == DEVICE_CATEGORY_PCI ? g_device_bus_pci : g_device_bus_platform;
    return device_manager_register_child(name, category, info, parent);
}

bool device_manager_bind(int index, const char* driver) {
    if (index < 0 || index >= MAX_DEVICES || !g_devices[index].used) {
        return false;
    }
    copy_bounded(g_devices[index].driver, driver, DEVICE_DRIVER_NAME_MAX);
    return true;
}

bool device_manager_get(int index, char* name_out, int* category_out, uint32_t* info_out) {
    if (index < 0 || index >= MAX_DEVICES || !g_devices[index].used) {
        return false;
    }
    copy_bounded(name_out, g_devices[index].name, 32);
    *category_out = g_devices[index].category;
    *info_out = g_devices[index].info;
    return true;
}

bool device_manager_get_in_category(int category, int category_index, char* name_out, uint32_t* info_out) {
    if (category_index < 0) {
        return false;
    }
    int seen = 0;
    int i = 0;
    while (i < MAX_DEVICES) {
        if (g_devices[i].used && g_devices[i].category == category) {
            if (seen == category_index) {
                copy_bounded(name_out, g_devices[i].name, 32);
                *info_out = g_devices[i].info;
                return true;
            }
            seen = seen + 1;
        }
        i = i + 1;
    }
    return false;
}

bool device_manager_node(int index, int* parent_out, char* driver_out) {
    if (index < 0 || index >= MAX_DEVICES || !g_devices[index].used) {
        return false;
    }
    *parent_out = g_devices[index].parent;
    copy_bounded(driver_out, g_devices[index].driver, DEVICE_DRIVER_NAME_MAX);
    return true;
}
