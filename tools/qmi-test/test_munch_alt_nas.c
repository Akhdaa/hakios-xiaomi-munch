/* Ported from printlndarling/hakios-thyme f5561db8bb58df6254cf0570761bdfd64f24319e. */
#include <assert.h>
#include <stdio.h>
#include <sys/hakios.nas.h>
#include "munch_alt_nas.h"

/* Literal NAS frames using the public QMI TLV layout. */
static const unsigned char registered[] = {
    2, 1, 0, 0x24, 0, 15, 0,
    2, 4, 0, 0, 0, 0, 0,
    1, 5, 0, 1, 2, 2, 2, 0
};
static const unsigned char disconnected[] = {
    4, 1, 0, 0x24, 0, 8, 0,
    1, 5, 0, 0, 3, 3, 0, 0
};
static const unsigned char lte_signal[] = {
    2, 2, 0, 0x4f, 0, 16, 0,
    2, 4, 0, 0, 0, 0, 0,
    0x14, 6, 0, 0xba, 0xf6, 0xa1, 0xff, 0x64, 0
};
static const unsigned char failed_signal[] = {
    2, 2, 0, 0x4f, 0, 16, 0,
    2, 4, 0, 1, 0, 1, 0,
    0x14, 6, 0, 0xba, 0xf6, 0xa1, 0xff, 0x64, 0
};

int main(void)
{
    struct hakios_nas_state state = {0};
    assert(munch_alt_nas_apply(&state, lte_signal, sizeof(lte_signal)) == 1);
    assert(state.has_signal && !state.registered && state.bars == 0);
    assert(munch_alt_nas_apply(&state, registered, sizeof(registered)) == 1);
    assert(state.registered && state.bars == 4);     /* the reading from before the registration counts */
    assert(munch_alt_nas_apply(&state, lte_signal, sizeof(lte_signal)) == 0);   /* the same reading again: no change */
    assert(state.radio_interface == 8 && state.dbm == -95 && state.bars == 4);
    assert(munch_alt_nas_apply(&state, failed_signal, sizeof(failed_signal)) == 0);
    assert(state.bars == 4);
    for (size_t n = 0; n < sizeof(lte_signal); n++) {
        assert(munch_alt_nas_apply(&state, lte_signal, n) == -1);
        assert(state.bars == 4);
    }
    assert(munch_alt_nas_apply(&state, disconnected, sizeof(disconnected)) == 1);
    assert(!state.registered && state.has_signal && state.bars == 0);   /* the last reading is kept, no bars */
    assert(munch_alt_nas_apply(&state, registered, sizeof(registered)) == 1);
    assert(state.registered && state.bars == 4);     /* ... and they come back with the registration */
    assert(munch_alt_nas_apply(&state, disconnected, sizeof(disconnected)) == 1);
    /* Unmeasured NR must not replace a valid LTE reading in the same response. */
    unsigned char dual_radio[sizeof(lte_signal) + 7] = {0};
    memcpy(dual_radio, lte_signal, sizeof(lte_signal));
    dual_radio[5] += 7;
    dual_radio[sizeof(lte_signal)] = 0x17;
    dual_radio[sizeof(lte_signal) + 1] = 4;
    state = (struct hakios_nas_state){0};
    assert(munch_alt_nas_apply(&state, dual_radio, sizeof(dual_radio)) == 1);
    assert(state.radio_interface == 8 && state.dbm == -95);
    puts("X55 NAS registration, signal priority and truncated frames passed");
    return 0;
}
