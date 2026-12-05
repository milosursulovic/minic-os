// Application manifest parser (Faza I point 14) - see manifest.h.

#include "manifest.h"

// A line as a [start, end) range with surrounding spaces trimmed.
typedef struct {
    const u8* start;
    const u8* end;
} span;

static span trim(const u8* start, const u8* end) {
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
    const u8* p = s.start;
    while (*word != '\0') {
        if (p >= s.end || *p != (u8) *word) {
            return false;
        }
        p = p + 1;
        word = word + 1;
    }
    return p == s.end;
}

// Copies s into out (NUL-terminated); false if it doesn't fit or is empty.
static bool span_copy(span s, char* out, u32 max) {
    u32 len = (u32) (s.end - s.start);
    if (len == 0 || len >= max) {
        return false;
    }
    u32 i = 0;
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
    const u8* space = value.start;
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
    } else {
        return false;
    }
    return true;
}

bool manifest_parse(const u8* text, u32 len, app_manifest* out) {
    out->name[0] = '\0';
    out->permissions = 0;
    out->prefix_count = 0;
    bool have_name = false;
    const u8* end = text + len;
    const u8* line_start = text;
    while (line_start < end) {
        const u8* line_end = line_start;
        while (line_end < end && *line_end != '\n') {
            line_end = line_end + 1;
        }
        span line = trim(line_start, line_end);
        line_start = line_end + 1;
        if (line.start == line.end || *line.start == '#') {
            continue;
        }
        const u8* colon = line.start;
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
        } else if (span_is(key, "permission")) {
            if (!parse_permission(value, out)) {
                return false;
            }
        } else {
            return false;
        }
    }
    return have_name;
}
