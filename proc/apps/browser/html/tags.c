// Tag names (tags.h): one fixed-width table, in enum order, which is also
// alphabetical, so lookup is a binary search. Fixed-width rows instead of
// a pointer table: the app's image is loaded without relocation.

#include "tags.h"

static const char g_tag_names[TAG_COUNT][16] = {
    "",           "a",          "address",  "annotation-xml", "applet",   "area",       "article",
    "aside",      "b",          "base",     "basefont",       "bgsound",  "big",        "blockquote",
    "body",       "br",         "button",   "caption",        "center",   "code",       "col",
    "colgroup",   "dd",         "desc",     "details",        "dialog",   "dir",        "div",
    "dl",         "dt",         "em",       "embed",          "fieldset", "figcaption", "figure",
    "font",       "footer",     "foreignobject", "form",      "frame",    "frameset",   "h1",
    "h2",         "h3",         "h4",       "h5",             "h6",       "head",       "header",
    "hgroup",     "hr",         "html",     "i",              "iframe",   "image",      "img",
    "input",      "keygen",     "li",       "link",           "listing",  "main",       "malignmark",
    "marquee",    "math",       "menu",     "meta",           "mglyph",   "mi",         "mn",
    "mo",         "ms",         "mtext",    "nav",            "nobr",     "noembed",    "noframes",
    "noscript",   "object",     "ol",       "optgroup",       "option",   "p",          "param",
    "plaintext",  "pre",        "rb",       "rp",             "rt",       "rtc",        "ruby",
    "s",          "script",     "search",   "section",        "select",   "small",      "source",
    "span",       "strike",     "strong",   "style",          "sub",      "summary",    "sup",
    "svg",        "table",      "tbody",    "td",             "template", "textarea",   "tfoot",
    "th",         "thead",      "title",    "tr",             "track",    "tt",         "u",
    "ul",         "var",        "wbr",      "xmp",
};

static int compare(const char* row, const char* name, uint32_t len) {
    for (uint32_t i = 0; i < 16; i++) {
        uint8_t a = (uint8_t) row[i];
        uint8_t b = i < len ? (uint8_t) name[i] : 0;
        if (a != b) {
            return a < b ? -1 : 1;
        }
        if (a == 0) {
            return 0;
        }
    }
    return len > 16 ? -1 : 0;
}

uint16_t html_tag_lookup(const char* name, uint32_t len) {
    if (len == 0 || len >= 16) {
        return TAG_UNKNOWN;
    }
    uint32_t lo = 1;
    uint32_t hi = TAG_COUNT;
    while (lo < hi) {
        uint32_t m = lo + (hi - lo) / 2;
        int c = compare(g_tag_names[m], name, len);
        if (c == 0) {
            return (uint16_t) m;
        }
        if (c < 0) {
            lo = m + 1;
        } else {
            hi = m;
        }
    }
    return TAG_UNKNOWN;
}

const char* html_tag_name(uint16_t tag) {
    return tag < TAG_COUNT ? g_tag_names[tag] : "";
}
