/* SPDX-License-Identifier: BSD-2-Clause
 * Based on xiongnemo/hakios-alioth c370eeb and 0cdc7a6, call audio by @otaviomorais (issue #7).
 */
#ifndef HAKIOS_MUNCH_CALL_H
#define HAKIOS_MUNCH_CALL_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum munch_call_route { MUNCH_CALL_RECEIVER, MUNCH_CALL_SPEAKER };
unsigned munch_call_stage(void);
unsigned munch_call_qrtr_mode(void);
bool munch_call_qrtr_input(bool dsp, const uint8_t *frame, unsigned length);
bool munch_call_qrtr_drain(bool dsp, int (*send)(const void *, unsigned));
void munch_call_qrtr_down(bool dsp);
void munch_call_codec_reset(void);
bool munch_call_codec_input(uint32_t dst, uint32_t node, uint32_t port, const uint8_t *msg, unsigned size);
void munch_call_codec_poll(uint32_t node, uint32_t port, uint64_t now,
    int (*send)(uint32_t, uint32_t, uint32_t, const void *, unsigned));
unsigned munch_call_registry(const uint8_t *req, unsigned length, uint8_t *out, unsigned room);
bool munch_call_sat_enabled(void);
void munch_call_status(const uint8_t *calls, unsigned count, unsigned line);
void munch_call_mute(bool mute);
void munch_call_link(bool satellite, uint64_t (*map_mailbox)(uintptr_t));
void munch_call_link_down(void);
bool munch_call_sat_poll(bool alternative);
void munch_call_sat_reset(void);
int munch_call_alt_context(bool event, unsigned id, uint64_t base, uint64_t size);
int munch_call_alt_command(unsigned id, bool start);
uint64_t munch_call_alt_map(uint64_t physical, uint64_t size);

int munch_call_route_take(void);
int munch_call_route_set(enum munch_call_route route, uint32_t percent);
int munch_call_route_release(void);
void munch_call_route_quiet(void);
bool munch_call_route_mic(void);
bool munch_call_route_healthy(void);

#ifdef __cplusplus
}
#endif
#endif
