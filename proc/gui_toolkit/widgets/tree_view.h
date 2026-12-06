#pragma once
#include "scroll_view.h"

// TreeView (Faza II point 21): a hierarchy of labelled nodes, shown as
// the depth-first list of nodes whose ancestors are all expanded, on a
// ScrollView. Clicking a node's arrow expands/collapses it; clicking the
// rest of the row selects it.

#define GT_TREE_MAX_NODES 64
#define GT_TREE_INDENT 16

#define GT_TREE_NONE 0
#define GT_TREE_SELECTED 1   // gt_tree_view_selected_node()
#define GT_TREE_TOGGLED 2    // ->toggled_node changed expansion
#define GT_TREE_SCROLLED 3

typedef struct {
    const char* label;
    int parent;
    int first_child;
    int next_sibling;
    int depth;
    bool expanded;
} gt_tree_node;

typedef struct {
    int window_id;
    int node_count;
    gt_tree_node nodes[GT_TREE_MAX_NODES];
    int visible[GT_TREE_MAX_NODES];  // node index of each visible row
    int visible_count;
    int toggled_node;
    gt_scroll_view sv;
} gt_tree_view;

static __attribute__((unused)) void gt_tree_view_draw_row(void* ctx, int row, gt_rect r, bool selected) {
    gt_tree_view* t = (gt_tree_view*) ctx;
    gt_tree_node* n = &t->nodes[t->visible[row]];
    gt_fill(t->window_id, r, selected ? 0x3875D7 : 0xFFFFFF);
    uint32_t fg = selected ? 0xFFFFFF : 0x202020;
    int32_t x = r.x + 4 + n->depth * GT_TREE_INDENT;
    if (n->first_child >= 0) {
        // U+25BE / U+25B8: small down / right-pointing triangles
        gt_text_in_box(t->window_id, x, r.y, r.height, fg, n->expanded ? "\xE2\x96\xBE" : "\xE2\x96\xB8");
    }
    gt_text_in_box(t->window_id, x + GT_TREE_INDENT, r.y, r.height, fg, n->label);
}

static __attribute__((unused)) void gt_tree_view_init(gt_tree_view* t, int window_id, gt_rect r) {
    t->window_id = window_id;
    t->node_count = 0;
    t->visible_count = 0;
    t->toggled_node = -1;
    gt_scroll_view_init(&t->sv, window_id, r, GT_UI_ROW_HEIGHT, &gt_tree_view_draw_row, t);
}

// parent = -1 for a top-level node. Returns the node index, or -1.
static __attribute__((unused)) int gt_tree_view_add(gt_tree_view* t, const char* label, int parent) {
    if (t->node_count >= GT_TREE_MAX_NODES || parent >= t->node_count) {
        return -1;
    }
    int i = t->node_count;
    gt_tree_node* n = &t->nodes[i];
    n->label = label;
    n->parent = parent;
    n->first_child = -1;
    n->next_sibling = -1;
    n->depth = parent >= 0 ? t->nodes[parent].depth + 1 : 0;
    n->expanded = false;
    // Append as the last child (or last top-level node), keeping order.
    int* link = NULL;
    if (parent >= 0) {
        link = &t->nodes[parent].first_child;
    } else {
        int k = 0;
        while (k < i && t->nodes[k].parent != -1) {
            k = k + 1;
        }
        if (k < i) {
            while (t->nodes[k].next_sibling >= 0) {
                k = t->nodes[k].next_sibling;
            }
            link = &t->nodes[k].next_sibling;
        }
    }
    if (link != NULL) {
        while (*link >= 0) {
            link = &t->nodes[*link].next_sibling;
        }
        *link = i;
    }
    t->node_count = i + 1;
    return i;
}

static __attribute__((unused)) void gt_tree_view_collect(gt_tree_view* t, int node) {
    while (node >= 0) {
        t->visible[t->visible_count] = node;
        t->visible_count = t->visible_count + 1;
        if (t->nodes[node].expanded) {
            gt_tree_view_collect(t, t->nodes[node].first_child);
        }
        node = t->nodes[node].next_sibling;
    }
}

// Rebuilds the visible list (keeping the selected node selected if it's
// still visible) and redraws.
static __attribute__((unused)) void gt_tree_view_refresh(gt_tree_view* t) {
    int selected_node = t->sv.selected >= 0 && t->sv.selected < t->visible_count ? t->visible[t->sv.selected] : -1;
    t->visible_count = 0;
    if (t->node_count > 0) {
        gt_tree_view_collect(t, 0);
    }
    t->sv.selected = -1;
    int row = 0;
    while (row < t->visible_count) {
        if (t->visible[row] == selected_node) {
            t->sv.selected = row;
        }
        row = row + 1;
    }
    gt_scroll_view_set_rows(&t->sv, t->visible_count);
}

static __attribute__((unused)) void gt_tree_view_set_expanded(gt_tree_view* t, int node, bool expanded) {
    if (node >= 0 && node < t->node_count && t->nodes[node].first_child >= 0) {
        t->nodes[node].expanded = expanded;
        gt_tree_view_refresh(t);
    }
}

static __attribute__((unused)) int gt_tree_view_selected_node(const gt_tree_view* t) {
    return t->sv.selected >= 0 && t->sv.selected < t->visible_count ? t->visible[t->sv.selected] : -1;
}

static __attribute__((unused)) int gt_tree_view_poll(gt_tree_view* t) {
    int32_t x;
    int32_t y;
    uint8_t buttons;
    bool have_mouse = gt_mouse_local(t->window_id, &x, &y, &buttons);
    int previous = t->sv.selected;
    int r = gt_scroll_view_poll(&t->sv);
    if (r == GT_SV_SCROLLED) {
        return GT_TREE_SCROLLED;
    }
    if (r != GT_SV_SELECTED || !have_mouse) {
        return GT_TREE_NONE;
    }
    int node = t->visible[t->sv.selected];
    int32_t arrow_x = t->sv.r.x + 4 + t->nodes[node].depth * GT_TREE_INDENT;
    if (t->nodes[node].first_child >= 0 && x >= arrow_x && x < arrow_x + GT_TREE_INDENT) {
        t->sv.selected = previous;  // an arrow click toggles, it doesn't select
        t->toggled_node = node;
        gt_tree_view_set_expanded(t, node, !t->nodes[node].expanded);
        return GT_TREE_TOGGLED;
    }
    return GT_TREE_SELECTED;
}
