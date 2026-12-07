/*
 * SPDX-License-Identifier: MIT
 * Physical-slot projection extends the single-line design from
 * JopangJovan/hackios-xnu-kernel-umi (924a0a0).
 */
#ifndef MUNCH_COMMCENTER_SLOTS_H
#define MUNCH_COMMCENTER_SLOTS_H

#include <stdbool.h>
#include "../../xnu/files/bsd/sys/hakios.munch_sim.h"

struct munch_cc_slots {
    unsigned physical[X55_SIM_LINES]; /* Indexed by logical slot minus one. */
    unsigned preferred;               /* 1-based logical slot, or zero. */
};

static inline int
munch_cc_nas_index(const struct x55_sim_status *cell, unsigned physical)
{
    int match = -1;
    if (!physical || physical > X55_SIM_LINES) return -1;
    for (unsigned i = 0; i < X55_SIM_LINES; i++) {
        if (!cell->line[i].nas_bound || cell->line[i].slot != physical) continue;
        if (match >= 0) return -1;
        match = (int)i;
    }
    return match;
}

static inline struct munch_cc_slots
munch_cc_slots(const struct x55_sim_status *cell, bool supports_two)
{
    struct munch_cc_slots slots = {0};
    unsigned selected = 0;
    if (cell->selected && cell->selected <= X55_SIM_LINES) {
        const struct x55_sim_line *line = &cell->line[cell->selected - 1];
        if (line->registered && munch_cc_nas_index(cell, line->slot) == cell->selected - 1 &&
            cell->card[line->slot - 1] == X55_SIM_READY) selected = line->slot;
    }
    if (supports_two && (cell->present_mask & 3u) == 3u &&
        cell->card[0] == X55_SIM_READY && cell->card[1] == X55_SIM_READY) {
        slots.physical[0] = 1;
        slots.physical[1] = 2;
        slots.preferred = selected;
    } else if (selected) {
        slots.physical[0] = selected;
        slots.preferred = 1;
    } else {
        for (unsigned i = 0; i < X55_SIM_LINES; i++) {
            if (!(cell->present_mask & (1u << i))) continue;
            if (!slots.physical[0] || cell->card[i] == X55_SIM_READY) slots.physical[0] = i + 1;
            if (cell->card[i] == X55_SIM_READY) break;
        }
    }
    return slots;
}

#endif
