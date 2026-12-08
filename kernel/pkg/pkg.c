// The application & package manager - see pkg.h.

#include "pkg.h"
#include "mapp.h"
#include "../fs/vfs/vfs.h"
#include "../mm/heap/heap.h"
#include "../security/exec_sign/exec_sign.h"
#include "../net/http/http.h"
#include "../gfx/png/png.h"
#include "../gfx/icons/icons.h"
#include "../lib/rand.h"
#include "../syscall/handlers/common.h"
#include "../../proc/process.h"

#define APPS_DIR "/apps"
#define CONFIG_PATH "/system/mpkg.cfg"
#define APP_IMAGE_MAX (512 * 1024)   // what spawn_process_from_path() loads
#define PACKAGE_MAX (2 * 1024 * 1024)
#define INDEX_MAX 16384
#define MAX_SOURCES 4
#define GUI_STACK_PAGES 16           // as compiled-in GUI apps (system.c)
#define GUI_STACK_OFFSET 0x80000

static pkg_info g_installed[PKG_MAX_INSTALLED];
static int g_installed_count;
static bool g_installed_valid;
static pkg_info g_available[PKG_MAX_AVAILABLE];
static int g_available_count;

// ---- strings ----

static uint32_t length_of(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static void copy_text(char* out, const char* in, uint32_t max) {
    uint32_t i = 0;
    while (i + 1 < max && in[i] != '\0') {
        out[i] = in[i];
        i++;
    }
    out[i] = '\0';
}

static void append_text(char* out, uint32_t max, const char* text) {
    uint32_t len = length_of(out);
    while (*text != '\0' && len + 1 < max) {
        out[len++] = *text++;
    }
    out[len] = '\0';
}

static bool same_text(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static bool starts_with(const char* s, const char* prefix) {
    while (*prefix != '\0') {
        if (*s++ != *prefix++) {
            return false;
        }
    }
    return true;
}

static void app_path(char* out, uint32_t max, const char* name, const char* file) {
    copy_text(out, APPS_DIR "/", max);
    append_text(out, max, name);
    if (file != NULL) {
        append_text(out, max, "/");
        append_text(out, max, file);
    }
}

// Dotted version order: "1.10" > "1.9". <0, 0, >0 like strcmp.
static int compare_versions(const char* a, const char* b) {
    while (*a != '\0' || *b != '\0') {
        uint32_t x = 0;
        uint32_t y = 0;
        while (*a >= '0' && *a <= '9') {
            x = x * 10 + (uint32_t) (*a++ - '0');
        }
        while (*b >= '0' && *b <= '9') {
            y = y * 10 + (uint32_t) (*b++ - '0');
        }
        if (x != y) {
            return x < y ? -1 : 1;
        }
        if (*a == '.') {
            a++;
        }
        if (*b == '.') {
            b++;
        }
    }
    return 0;
}

// ---- reading what an installed app says about itself ----

// The signed manifest of an image; false if it isn't a validly signed
// executable with a valid manifest.
static bool manifest_of(const uint8_t* image, uint32_t len, app_manifest* out) {
    const uint8_t* payload;
    uint32_t payload_len;
    const uint8_t* text;
    uint32_t text_len;
    return exec_sign_verify(image, len, &payload, &payload_len, &text, &text_len) && text != NULL
        && manifest_parse(text, text_len, out);
}

static void info_from_manifest(const app_manifest* m, pkg_info* out) {
    copy_text(out->name, m->name, sizeof(out->name));
    copy_text(out->title, m->title, sizeof(out->title));
    copy_text(out->version, m->version, sizeof(out->version));
    out->permissions = m->permissions;
    out->installed = true;
    out->update = false;
    out->installed_version[0] = '\0';
    out->file[0] = '\0';
    out->source[0] = '\0';
}

static void rebuild_installed(void) {
    g_installed_count = 0;
    uint8_t* image = (uint8_t*) kalloc(APP_IMAGE_MAX);
    if (image == NULL) {
        return;
    }
    for (int slot = 0; slot < 16 && g_installed_count < PKG_MAX_INSTALLED; slot++) {
        char name[VFS_LIST_NAME_MAX];
        uint32_t size;
        bool is_dir;
        if (!vfs_list_entry(APPS_DIR, slot, name, &size, &is_dir) || !is_dir) {
            continue;
        }
        char path[96];
        app_path(path, sizeof(path), name, "app");
        int n = vfs_read(path, image, APP_IMAGE_MAX, 0);
        app_manifest m;
        // Only folders holding a validly signed app whose manifest names
        // that same folder count as installed.
        if (n > 0 && manifest_of(image, (uint32_t) n, &m) && same_text(m.name, name)) {
            info_from_manifest(&m, &g_installed[g_installed_count++]);
        }
    }
    kfree(image);
    g_installed_valid = true;
}

int pkg_installed_count(void) {
    if (!g_installed_valid) {
        rebuild_installed();
    }
    return g_installed_count;
}

bool pkg_installed_at(int index, pkg_info* out) {
    if (index < 0 || index >= pkg_installed_count()) {
        return false;
    }
    *out = g_installed[index];
    return true;
}

bool pkg_find_installed(const char* name, pkg_info* out) {
    for (int i = 0; i < pkg_installed_count(); i++) {
        if (same_text(g_installed[i].name, name)) {
            if (out != NULL) {
                *out = g_installed[i];
            }
            return true;
        }
    }
    return false;
}

// ---- install / remove ----

// Deletes /apps/<name>/ and everything in it.
static bool remove_files(const char* name) {
    char dir[96];
    app_path(dir, sizeof(dir), name, NULL);
    for (int pass = 0; pass < 16; pass++) {
        bool any = false;
        for (int slot = 0; slot < 16; slot++) {
            char file[VFS_LIST_NAME_MAX];
            uint32_t size;
            bool is_dir;
            if (vfs_list_entry(dir, slot, file, &size, &is_dir)) {
                char path[96];
                app_path(path, sizeof(path), name, file);
                vfs_delete(path, 0);
                any = true;
            }
        }
        if (!any) {
            break;
        }
    }
    return vfs_delete(dir, 0);
}

bool pkg_install_image(const uint8_t* data, uint32_t len, pkg_info* out, const char** why) {
    *why = "";
    if (len < sizeof(mapp_header)) {
        *why = "not a package";
        return false;
    }
    const mapp_header* h = (const mapp_header*) data;
    if (h->magic != MAPP_MAGIC || h->version != MAPP_VERSION || h->file_count == 0
        || h->file_count > MAPP_MAX_FILES
        || sizeof(mapp_header) + (uint64_t) h->file_count * sizeof(mapp_entry) > len) {
        *why = "not a package (bad header)";
        return false;
    }
    const mapp_entry* entries = (const mapp_entry*) (data + sizeof(mapp_header));
    int app = -1;
    for (int i = 0; i < h->file_count; i++) {
        const mapp_entry* e = &entries[i];
        if ((uint64_t) e->offset + e->size > len || e->name[0] == '\0' || e->name[MAPP_FILE_NAME_MAX - 1] != '\0') {
            *why = "damaged package";
            return false;
        }
        for (int k = 0; e->name[k] != '\0'; k++) {
            if (e->name[k] == '/') {
                *why = "a file name with a path in it";
                return false;
            }
        }
        if (same_text(e->name, "app")) {
            app = i;
        }
    }
    app_manifest m;
    if (app < 0 || !manifest_of(data + entries[app].offset, entries[app].size, &m)) {
        *why = "the program isn't validly signed, or its manifest is invalid";
        return false;
    }
    if (entries[app].size > APP_IMAGE_MAX) {
        *why = "the program is too big to load";
        return false;
    }
    // Replacing an installed version: only now that the new one checked out.
    char dir[96];
    app_path(dir, sizeof(dir), m.name, NULL);
    uint32_t size;
    bool is_dir;
    uint8_t uid;
    uint8_t mode;
    if (vfs_stat(dir, &size, &is_dir, &uid, &mode)) {
        remove_files(m.name);
    }
    if (!vfs_mkdir(dir)) {
        g_installed_valid = false;
        *why = "can't create its folder in /apps";
        return false;
    }
    for (int i = 0; i < h->file_count; i++) {
        char path[96];
        app_path(path, sizeof(path), m.name, entries[i].name);
        uint8_t* bytes = (uint8_t*) data + entries[i].offset;
        if (!vfs_write(path, bytes, entries[i].size, 0)) {
            remove_files(m.name);
            g_installed_valid = false;
            *why = "the system disk is full";
            return false;
        }
    }
    g_installed_valid = false;
    if (out != NULL) {
        info_from_manifest(&m, out);
    }
    return true;
}

bool pkg_remove(const char* name, const char** why) {
    *why = "";
    if (!pkg_find_installed(name, NULL)) {
        *why = "not installed";
        return false;
    }
    bool ok = remove_files(name);
    g_installed_valid = false;
    if (!ok) {
        *why = "couldn't delete its files";
    }
    return ok;
}

// ---- repositories ----

// Reads a whole file - from a repository URL or a VFS path - into a new
// buffer (kfree it). NULL if it can't.
static uint8_t* fetch(const char* location, uint32_t max, uint32_t* len_out) {
    uint8_t* buf = (uint8_t*) kalloc(max + 1);
    if (buf == NULL) {
        return NULL;
    }
    if (starts_with(location, "http://")) {
        http_response_t resp;
        if (!http_fetch(location, buf, max, &resp) || resp.status_code != 200 || resp.body_len < 0) {
            kfree(buf);
            return NULL;
        }
        // Move the body to the start (it points into buf, after the headers).
        uint32_t n = (uint32_t) resp.body_len;
        for (uint32_t i = 0; i < n; i++) {
            buf[i] = resp.body[i];
        }
        *len_out = n;
        return buf;
    }
    int n = vfs_read(location, buf, max + 1, 0);
    if (n < 0 || (uint32_t) n > max) {
        kfree(buf);
        return NULL;
    }
    *len_out = (uint32_t) n;
    return buf;
}

static int load_sources(char sources[MAX_SOURCES][PKG_FILE_MAX]) {
    int count = 0;
    uint8_t text[512];
    int n = vfs_read(CONFIG_PATH, text, sizeof(text) - 1, 0);
    if (n > 0) {
        int i = 0;
        while (i < n && count < MAX_SOURCES) {
            int k = 0;
            while (i < n && text[i] != '\n' && text[i] != '\r') {
                if (k < PKG_FILE_MAX - 1) {
                    sources[count][k++] = (char) text[i];
                }
                i++;
            }
            while (k > 0 && sources[count][k - 1] == ' ') {
                k--;
            }
            sources[count][k] = '\0';
            while (i < n && (text[i] == '\n' || text[i] == '\r')) {
                i++;
            }
            if (k > 0 && sources[count][0] != '#') {
                count++;
            }
        }
    }
    if (count == 0) {
        copy_text(sources[0], "/ext2/repo", PKG_FILE_MAX);
        copy_text(sources[1], "http://10.0.2.2:8000", PKG_FILE_MAX);
        count = 2;
    }
    return count;
}

// One index line: "<name> <version> <file> <title...>".
static bool parse_index_line(const char* line, uint32_t len, pkg_info* out) {
    char fields[3][PKG_FILE_MAX];
    uint32_t i = 0;
    for (int f = 0; f < 3; f++) {
        while (i < len && line[i] == ' ') {
            i++;
        }
        uint32_t k = 0;
        while (i < len && line[i] != ' ') {
            if (k < PKG_FILE_MAX - 1) {
                fields[f][k++] = line[i];
            }
            i++;
        }
        fields[f][k] = '\0';
        if (k == 0) {
            return false;
        }
    }
    while (i < len && line[i] == ' ') {
        i++;
    }
    copy_text(out->name, fields[0], sizeof(out->name));
    copy_text(out->version, fields[1], sizeof(out->version));
    copy_text(out->file, fields[2], sizeof(out->file));
    uint32_t t = 0;
    while (i < len && t + 1 < sizeof(out->title)) {
        out->title[t++] = line[i++];
    }
    out->title[t] = '\0';
    if (t == 0) {
        copy_text(out->title, out->name, sizeof(out->title));
    }
    return true;
}

int pkg_refresh_available(void) {
    g_available_count = 0;
    char sources[MAX_SOURCES][PKG_FILE_MAX];
    int count = load_sources(sources);
    bool any = false;
    for (int s = 0; s < count; s++) {
        char url[PKG_FILE_MAX + 16];
        copy_text(url, sources[s], sizeof(url));
        append_text(url, sizeof(url), "/index.txt");
        uint32_t len = 0;
        uint8_t* text = fetch(url, INDEX_MAX, &len);
        if (text == NULL) {
            continue;
        }
        any = true;
        uint32_t i = 0;
        while (i < len && g_available_count < PKG_MAX_AVAILABLE) {
            uint32_t start = i;
            while (i < len && text[i] != '\n' && text[i] != '\r') {
                i++;
            }
            pkg_info p;
            if (i > start && text[start] != '#' && parse_index_line((const char*) &text[start], i - start, &p)) {
                // The first repository offering a name wins.
                bool dup = false;
                for (int k = 0; k < g_available_count; k++) {
                    dup = dup || same_text(g_available[k].name, p.name);
                }
                if (!dup) {
                    copy_text(p.source, sources[s], sizeof(p.source));
                    pkg_info inst;
                    p.installed = pkg_find_installed(p.name, &inst);
                    copy_text(p.installed_version, p.installed ? inst.version : "", sizeof(p.installed_version));
                    p.update = p.installed && compare_versions(p.version, inst.version) > 0;
                    p.permissions = 0;
                    g_available[g_available_count++] = p;
                }
            }
            while (i < len && (text[i] == '\n' || text[i] == '\r')) {
                i++;
            }
        }
        kfree(text);
    }
    return any ? g_available_count : -1;
}

int pkg_available_count(void) {
    return g_available_count;
}

bool pkg_available_at(int index, pkg_info* out) {
    if (index < 0 || index >= g_available_count) {
        return false;
    }
    *out = g_available[index];
    return true;
}

bool pkg_install(const char* name_or_path, pkg_info* out, const char** why) {
    char location[PKG_FILE_MAX * 2];
    if (name_or_path[0] == '/' || starts_with(name_or_path, "http://")) {
        copy_text(location, name_or_path, sizeof(location));
    } else {
        if (pkg_refresh_available() < 0) {
            *why = "no repository could be read";
            return false;
        }
        int found = -1;
        for (int i = 0; i < g_available_count; i++) {
            if (same_text(g_available[i].name, name_or_path)) {
                found = i;
            }
        }
        if (found < 0) {
            *why = "no repository has it";
            return false;
        }
        copy_text(location, g_available[found].source, sizeof(location));
        append_text(location, sizeof(location), "/");
        append_text(location, sizeof(location), g_available[found].file);
    }
    uint32_t len = 0;
    uint8_t* data = fetch(location, PACKAGE_MAX, &len);
    if (data == NULL) {
        *why = "couldn't read the package";
        return false;
    }
    bool ok = pkg_install_image(data, len, out, why);
    kfree(data);
    return ok;
}

// ---- running ----

int pkg_launch(const char* name) {
    pkg_info info;
    if (!pkg_find_installed(name, &info)) {
        return -1;
    }
    char path[96];
    app_path(path, sizeof(path), name, "app");
    uint64_t load = randomize_load_vaddr(BUILTIN_LOAD_BASE);
    int index = spawn_process_from_path(path, load, load + GUI_STACK_OFFSET, GUI_STACK_PAGES);
    if (index >= 0) {
        process_set_name(index, name);
    }
    return index;
}

bool pkg_icon(const char* name, uint32_t size, uint32_t* out) {
    if (size == 0 || size > ICON_SOURCE_SIZE || !pkg_find_installed(name, NULL)) {
        return false;
    }
    char path[96];
    app_path(path, sizeof(path), name, "icon.png");
    uint32_t len = 0;
    uint8_t* png = fetch(path, 65536, &len);
    if (png == NULL) {
        return false;
    }
    image img;
    bool ok = png_decode_argb(png, len, &img);
    kfree(png);
    if (!ok) {
        return false;
    }
    ok = icon_scale(&img, size, out);
    kfree((void*) img.pixels);
    return ok;
}
