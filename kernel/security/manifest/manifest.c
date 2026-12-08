// Application manifest parser (Faza I point 14) - see manifest.h.

#include "manifest.h"

// A line as a [start, end) range with surrounding spaces trimmed.
typedef struct {
    const uint8_t* start;
    const uint8_t* end;
} span;

static span trim(const uint8_t* start, const uint8_t* end) {
    while (start < end && (*start == ' ' || *start == '\t' || *start == '\r')) {
        start = start + 1;
    }
    while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) {
        end = end - 1;
    }
    span s;
    s.start = start;
    s.end = end;
    return s;
}

static bool span_is(span s, const char* word) {
    const uint8_t* p = s.start;
    while (*word != '\0') {
        if (p >= s.end || *p != (uint8_t) *word) {
            return false;
        }
        p = p + 1;
        word = word + 1;
    }
    return p == s.end;
}

// Copies s into out (NUL-terminated); false if it doesn't fit or is empty.
static bool span_copy(span s, char* out, uint32_t max) {
    uint32_t len = (uint32_t) (s.end - s.start);
    if (len == 0 || len >= max) {
        return false;
    }
    uint32_t i = 0;
    while (i < len) {
        out[i] = (char) s.start[i];
        i = i + 1;
    }
    out[len] = '\0';
    return true;
}

static bool valid_prefix(const char* p) {
    if (p[0] != '/') {
        return false;
    }
    int i = 0;
    while (p[i] != '\0') {
        if (p[i] == '.' && p[i + 1] == '.') {
            return false;
        }
        if (p[i] == ' ' || p[i] == '*') {
            return false;
        }
        i = i + 1;
    }
    return i == 1 || p[i - 1] != '/';
}

static bool parse_permission(span value, app_manifest* out) {
    // "files <prefix>" - split on the first space.
    const uint8_t* space = value.start;
    while (space < value.end && *space != ' ') {
        space = space + 1;
    }
    span word = trim(value.start, space);
    if (span_is(word, "files")) {
        if (out->prefix_count >= MANIFEST_MAX_PREFIXES) {
            return false;
        }
        char* dst = out->prefixes[out->prefix_count];
        if (!span_copy(trim(space, value.end), dst, MANIFEST_PREFIX_MAX) || !valid_prefix(dst)) {
            return false;
        }
        out->prefix_count = out->prefix_count + 1;
        return true;
    }
    if (space != value.end) {
        return false;  // only "files" takes an argument
    }
    if (span_is(word, "network")) {
        out->permissions = out->permissions | MANIFEST_PERM_NETWORK;
    } else if (span_is(word, "spawn")) {
        out->permissions = out->permissions | MANIFEST_PERM_SPAWN;
    } else if (span_is(word, "devices")) {
        out->permissions = out->permissions | MANIFEST_PERM_DEVICES;
    } else if (span_is(word, "services")) {
        out->permissions = out->permissions | MANIFEST_PERM_SERVICES;
    } else if (span_is(word, "clipboard")) {
        out->permissions = out->permissions | MANIFEST_PERM_CLIPBOARD;
    } else {
        return false;
    }
    return true;
}

static void span_copy_text(char* out, const char* in, uint32_t max) {
    uint32_t i = 0;
    while (i + 1 < max && in[i] != '\0') {
        out[i] = in[i];
        i++;
    }
    out[i] = '\0';
}

// a-z 0-9 - _ only: the name becomes a folder under /apps.
static bool valid_name(const char* name) {
    if (name[0] == '\0') {
        return false;
    }
    for (int i = 0; name[i] != '\0'; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
    }
    return true;
}

static bool valid_version(const char* v) {
    if (v[0] < '0' || v[0] > '9') {
        return false;
    }
    for (int i = 0; v[i] != '\0'; i++) {
        if (!((v[i] >= '0' && v[i] <= '9') || v[i] == '.')) {
            return false;
        }
    }
    return true;
}

bool manifest_parse(const uint8_t* text, uint32_t len, app_manifest* out) {
    out->name[0] = '\0';
    out->title[0] = 0;
    out->version[0] = 0;
    out->permissions = 0;
    out->prefix_count = 0;
    bool have_name = false;
    const uint8_t* end = text + len;
    const uint8_t* line_start = text;
    while (line_start < end) {
        const uint8_t* line_end = line_start;
        while (line_end < end && *line_end != '\n') {
            line_end = line_end + 1;
        }
        span line = trim(line_start, line_end);
        line_start = line_end + 1;
        if (line.start == line.end || *line.start == '#') {
            continue;
        }
        const uint8_t* colon = line.start;
        while (colon < line.end && *colon != ':') {
            colon = colon + 1;
        }
        if (colon == line.end) {
            return false;
        }
        span key = trim(line.start, colon);
        span value = trim(colon + 1, line.end);
        if (span_is(key, "name")) {
            if (have_name || !span_copy(value, out->name, MANIFEST_NAME_MAX)) {
                return false;
            }
            have_name = true;
        } else if (span_is(key, "title")) {
            if (out->title[0] != 0 || !span_copy(value, out->title, MANIFEST_TITLE_MAX)) {
                return false;
            }
        } else if (span_is(key, "version")) {
            if (out->version[0] != 0 || !span_copy(value, out->version, MANIFEST_VERSION_MAX)
                || !valid_version(out->version)) {
                return false;
            }
        } else if (span_is(key, "permission")) {
            if (!parse_permission(value, out)) {
                return false;
            }
        } else {
            return false;
        }
    }
    if (!have_name || !valid_name(out->name)) {
        return false;
    }
    if (out->title[0] == 0) {
        span_copy_text(out->title, out->name, MANIFEST_TITLE_MAX);
    }
    if (out->version[0] == 0) {
        span_copy_text(out->version, "1.0", MANIFEST_VERSION_MAX);
    }
    return true;
}
