#include "pkg.h"
#include "../../../kernel/pkg/pkg.h"
#include "../../../kernel/drivers/io/io.h"
#include "../../../kernel/lib/strings.h"

static void out(const char* s) {
    serial_print(s);
    vga_print(s);
}

static void line(const char* a, const char* b, const char* c, const char* d) {
    out(a);
    out(b);
    out(c);
    out(d);
    new_line();
}

static bool is(const char* s, const char* word) {
    int i = 0;
    while (word[i] != '\0') {
        if (s[i] != word[i]) {
            return false;
        }
        i++;
    }
    return s[i] == '\0' || s[i] == ' ';
}

static const char* argument(const char* s) {
    while (*s != '\0' && *s != ' ') {
        s++;
    }
    while (*s == ' ') {
        s++;
    }
    return s;
}

static void list_installed(void) {
    int n = pkg_installed_count();
    if (n == 0) {
        line("mpkg: no packages installed", "", "", "");
    }
    for (int i = 0; i < n; i++) {
        pkg_info p;
        pkg_installed_at(i, &p);
        line(p.name, " ", p.version, "");
    }
}

static void list_available(void) {
    int n = pkg_refresh_available();
    if (n < 0) {
        line("mpkg: no repository could be read", "", "", "");
        return;
    }
    for (int i = 0; i < n; i++) {
        pkg_info p;
        pkg_available_at(i, &p);
        const char* state = p.update ? "  (update from " : (p.installed ? "  (installed)" : "");
        out(p.name);
        out(" ");
        out(p.version);
        out(" - ");
        out(p.title);
        out(state);
        if (p.update) {
            out(p.installed_version);
            out(")");
        }
        new_line();
    }
}

static void install(const char* what) {
    pkg_info p;
    const char* why = "";
    if (pkg_install(what, &p, &why)) {
        line("mpkg: installed ", p.name, " ", p.version);
    } else {
        line("mpkg: can't install ", what, ": ", why);
    }
}

static void update_all(void) {
    if (pkg_refresh_available() < 0) {
        line("mpkg: no repository could be read", "", "", "");
        return;
    }
    // Copy the names first: installing refreshes the list underneath.
    char names[PKG_MAX_AVAILABLE][MANIFEST_NAME_MAX];
    int count = 0;
    for (int i = 0; i < pkg_available_count(); i++) {
        pkg_info p;
        pkg_available_at(i, &p);
        if (p.update) {
            int k = 0;
            while (p.name[k] != '\0' && k < MANIFEST_NAME_MAX - 1) {
                names[count][k] = p.name[k];
                k++;
            }
            names[count][k] = '\0';
            count++;
        }
    }
    if (count == 0) {
        line("mpkg: everything is up to date", "", "", "");
    }
    for (int i = 0; i < count; i++) {
        install(names[i]);
    }
}

void cmd_mpkg(const char* line_text) {
    const char* args = argument(line_text);  // past "mpkg"
    const char* target = argument(args);
    if (is(args, "list")) {
        list_installed();
    } else if (is(args, "available")) {
        list_available();
    } else if (is(args, "install") && *target != '\0') {
        install(target);
    } else if (is(args, "remove") && *target != '\0') {
        const char* why = "";
        if (pkg_remove(target, &why)) {
            line("mpkg: removed ", target, "", "");
        } else {
            line("mpkg: can't remove ", target, ": ", why);
        }
    } else if (is(args, "update")) {
        update_all();
    } else {
        line("usage: mpkg list | available | install <name|path.mapp> | remove <name> | update", "", "", "");
    }
}
