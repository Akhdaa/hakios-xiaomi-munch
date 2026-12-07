/*
 * SPDX-License-Identifier: APSL-2.0
 * Adapted from printlndarling/hakios-thyme f5561db8bb58df6254cf0570761bdfd64f24319e.
 * Munch clients and the native QMUX bridge share one mission-thread-owned transport.
 */
#ifndef _SYS_HAKIOS_MUNCH_MODEM_CLIENTS_H_
#define _SYS_HAKIOS_MUNCH_MODEM_CLIENTS_H_
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

bool hakios_munch_alt_modem(void);
void hakios_munch_pcie2_start(void);
void hakios_munch_pcie2_quiesce(void);
void hakios_munch_pcie2_stop(void);
int munch_alt_transport_pump(void);
int munch_alt_transport_send(uint32_t local, uint32_t node, uint32_t port, const void *data, uint32_t bytes);

bool munch_alt_clients_native(void);
void munch_alt_clients_online(bool published);
void munch_alt_clients_lost(void);
void munch_alt_clients_link(bool available);
bool munch_alt_clients_pdp(bool internet_active);
void munch_alt_clients_tick(void);
void munch_alt_clients_server(bool arrived, uint32_t service, uint32_t instance, uint32_t node, uint32_t port);
bool munch_alt_clients_receive(uint32_t local, uint32_t node, uint32_t port, const void *body, uint32_t bytes);
bool munch_alt_clients_input(uint32_t mux, const uint8_t *ip, uint32_t bytes);
uint32_t munch_alt_clients_take(uint8_t *mux, uint8_t *ip, uint32_t capacity);
#ifdef __cplusplus
}
#endif
#endif
