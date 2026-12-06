#pragma once
#include "widget_common.h"

// Box layout (Faza II point 21): lays items out along one axis inside an
// area - each item either a fixed size or a stretch weight sharing what's
// left - with outer padding and spacing between items. Items fill the
// cross axis. A computed rect can be the area of a nested layout, which
// is how rows of columns (and the reverse) are built.

#define GT_LAYOUT_MAX_ITEMS 16

typedef struct {
    gt_rect area;
    bool vertical;
    uint32_t padding;
    uint32_t spacing;
    int count;
    uint32_t fixed[GT_LAYOUT_MAX_ITEMS];   // 0 = stretch item
    uint32_t weight[GT_LAYOUT_MAX_ITEMS];
    gt_rect item[GT_LAYOUT_MAX_ITEMS];     // results of gt_layout_compute()
} gt_layout;

static __attribute__((unused)) void gt_layout_init(gt_layout* l, gt_rect area, bool vertical, uint32_t padding,
                                                   uint32_t spacing) {
    l->area = area;
    l->vertical = vertical;
    l->padding = padding;
    l->spacing = spacing;
    l->count = 0;
}

static __attribute__((unused)) int gt_layout_add_fixed(gt_layout* l, uint32_t size) {
    if (l->count >= GT_LAYOUT_MAX_ITEMS || size == 0) {
        return -1;
    }
    l->fixed[l->count] = size;
    l->weight[l->count] = 0;
    l->count = l->count + 1;
    return l->count - 1;
}

static __attribute__((unused)) int gt_layout_add_stretch(gt_layout* l, uint32_t weight) {
    if (l->count >= GT_LAYOUT_MAX_ITEMS || weight == 0) {
        return -1;
    }
    l->fixed[l->count] = 0;
    l->weight[l->count] = weight;
    l->count = l->count + 1;
    return l->count - 1;
}

// Stretch items split the leftover space by weight; the last stretch
// item takes the rounding remainder, so the items always end exactly at
// the far padding edge.
static __attribute__((unused)) void gt_layout_compute(gt_layout* l) {
    uint32_t main = l->vertical ? l->area.height : l->area.width;
    uint32_t cross = l->vertical ? l->area.width : l->area.height;
    uint32_t inner_cross = cross > 2 * l->padding ? cross - 2 * l->padding : 0;
    uint32_t used = 2 * l->padding + (l->count > 0 ? (uint32_t) (l->count - 1) * l->spacing : 0);
    uint32_t total_weight = 0;
    int last_stretch = -1;
    int i = 0;
    while (i < l->count) {
        used = used + l->fixed[i];
        total_weight = total_weight + l->weight[i];
        if (l->weight[i] != 0) {
            last_stretch = i;
        }
        i = i + 1;
    }
    uint32_t leftover = main > used ? main - used : 0;
    uint32_t given = 0;
    int32_t at = (int32_t) l->padding;
    i = 0;
    while (i < l->count) {
        uint32_t size = l->fixed[i];
        if (l->weight[i] != 0) {
            size = i == last_stretch ? leftover - given : leftover * l->weight[i] / total_weight;
            given = given + size;
        }
        if (l->vertical) {
            l->item[i] = gt_make_rect(l->area.x + (int32_t) l->padding, l->area.y + at, inner_cross, size);
        } else {
            l->item[i] = gt_make_rect(l->area.x + at, l->area.y + (int32_t) l->padding, size, inner_cross);
        }
        at = at + (int32_t) (size + l->spacing);
        i = i + 1;
    }
}
