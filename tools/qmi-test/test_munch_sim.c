/* Synthetic QMI fixtures for the X55 SIM and signal profile.
 * The standby Signal Strength fixture follows the Munch NAS 0x20 observation.
 */
#include <assert.h>
#include <sys/hakios.munch_sim_wire.h>

static void
test_card_status(void)
{
	/* One present USIM in logical slot 2, on secondary GW. */
	uint8_t card[] = {
		0xff, 0xff, 0xff, 0xff, 0, 1, 0xff, 0xff, 2,
		0, 0, 0, 0, 0, 0,
		1, 0, 0, 0, 0, 1,
		2, 2, 0, 0, 0, 0, 1, 0xa0, 0, 1, 3, 0, 0, 0, 0,
	};
	struct sdx55_cell_status state;

	assert(x55_sim_decode_cards(card, sizeof(card), &state) == 0);
	assert(x55_sim_slot_state(&state, 0) == X55_SIM_ABSENT);
	assert(x55_sim_slot_state(&state, 1) == X55_SIM_PIN);
	assert(state.gw[1].slot == 1);
	assert(sdx55_uim_provision_slot(&state) == 0);
	card[22] = 3;
	assert(x55_sim_decode_cards(card, sizeof(card), &state) == 0);
	assert(x55_sim_slot_state(&state, 1) == X55_SIM_PUK);
	card[22] = 7;
	card[30] = 2;
	assert(x55_sim_decode_cards(card, sizeof(card), &state) == 0);
	assert(x55_sim_slot_state(&state, 1) == X55_SIM_READY);
	card[4] = 9;
	assert(x55_sim_decode_cards(card, sizeof(card), &state) != 0);
	assert(x55_sim_decode_cards(card, sizeof(card) - 1, &state) != 0);

	/* Activation is only for a detected USIM with no active GW session or PIN request. */
	card[4] = card[5] = 0xff;
	card[22] = 1;
	card[30] = 0;
	assert(x55_sim_decode_cards(card, sizeof(card), &state) == 0);
	assert(sdx55_uim_provision_slot(&state) == 2);
	uint8_t activate[32];
	assert(sdx55_uim_provision_request(7, 2, &state, activate, sizeof(activate)) == 18);
	assert(activate[3] == 0x38 && activate[10] == 2 && activate[11] == 1 && activate[15] == 2);
	card[30] = 1;
	assert(x55_sim_decode_cards(card, sizeof(card), &state) == 0);
	assert(sdx55_uim_provision_request(7, 2, &state, activate, sizeof(activate)) == 0);
}

static void
test_signal_info(void)
{
	/* LTE: -101 RSRP, -10 RSRQ, +12.6 SNR. NR: -89, -12, +24.5. */
	const uint8_t signal[] = {
		0x14, 6, 0, 0xba, 0xf6, 0x9b, 0xff, 126, 0,
		0x17, 4, 0, 0xa7, 0xff, 245, 0,
		0x18, 2, 0, 0xf4, 0xff,
	};
	struct x55_sim_signal lte, nr;

	assert(x55_sim_decode_signal(signal, sizeof(signal), &lte, &nr) == 0);
	assert(lte.valid == 7 && lte.rsrp == -101 && lte.rsrq == -10 && lte.sinr_tenth == 126);
	assert(nr.valid == 7 && nr.rsrp == -89 && nr.rsrq == -12 && nr.sinr_tenth == 245);
	assert(x55_sim_decode_signal(signal, 9, &lte, &nr) == 0 && nr.valid == 0);
	assert(x55_sim_decode_signal(signal, sizeof(signal) - 1, &lte, &nr) != 0);
	const uint8_t no_rsrp[] = {0x17, 4, 0, 0xff, 0x7f, 0, 0};
	assert(x55_sim_decode_signal(no_rsrp, sizeof(no_rsrp), &lte, &nr) == 0);
	assert(nr.valid == X55_SIM_SINR && nr.sinr_tenth == 0);

	/* A firmware extension after the standard LTE fields leaves them intact. */
	const uint8_t extended_lte[] = {0x14, 7, 0, 0xba, 0xf6, 0x9b, 0xff, 126, 0, 0};
	assert(x55_sim_decode_signal(extended_lte, sizeof(extended_lte), &lte, &nr) == 0);
	assert(lte.valid == 7 && lte.rsrp == -101);
}

static void
test_lte_strength(void)
{
	const uint8_t strength[] = {
		0x01, 2, 0, 0xba, 8,
		0x16, 2, 0, 0xf6, 8,
		0x17, 2, 0, 126, 0,
		0x18, 2, 0, 0x9b, 0xff,
	};
	struct x55_sim_signal lte = {.valid = X55_SIM_RSRQ, .rsrq = -12};
	uint8_t request[12];
	struct x55_sim_rssi rssi;

	assert(x55_sim_strength_request(7, request, sizeof(request)) == sizeof(request));
	assert(request[3] == 0x20 && request[5] == 5 && request[7] == 0x10 && request[10] == 0xe0);
	assert(x55_sim_decode_strength(strength, sizeof(strength), &lte, &rssi) == 0);
	assert(lte.valid == 7 && lte.rsrp == -101 && lte.rsrq == -12 && lte.sinr_tenth == 126);
	assert(x55_sim_decode_strength(strength, sizeof(strength) - 1, &lte, &rssi) != 0);
	assert(lte.valid == 7 && lte.rsrp == -101);
	lte = (struct x55_sim_signal){0};
	assert(x55_sim_decode_strength(strength, 5, &lte, &rssi) == 0 && lte.valid == 0);
	const uint8_t sentinel[] = {0x18, 2, 0, 0xff, 0x7f};
	assert(x55_sim_decode_strength(sentinel, sizeof(sentinel), &lte, &rssi) == 0 && lte.valid == 0);
}

static void
test_standby_strength(void)
{
	const uint8_t reply[] = {2, 4, 0, 0, 0, 0, 0, 1, 2, 0, 0xa6, 8};
	const uint8_t duplicate[] = {1, 2, 0, 0xa6, 8, 1, 2, 0, 0xa6, 8};
	const uint8_t unavailable[] = {1, 2, 0, 0x80, 8};
	const uint8_t no_radio[] = {1, 2, 0, 0xa6, 0};
	struct x55_sim_signal lte = {0};
	struct x55_sim_rssi rssi = {0};

	assert(x55_sim_decode_strength(reply, sizeof(reply), &lte, &rssi) == 0);
	assert(lte.valid == 0 && rssi.dbm == -90 && rssi.radio == 8);
	assert(x55_sim_rssi_bars(rssi.dbm) == 3);
	assert(x55_sim_rssi_bars(-105) == 1 && x55_sim_rssi_bars(-100) == 2);
	assert(x55_sim_rssi_bars(-80) == 4);
	assert(x55_sim_decode_strength(reply, sizeof(reply) - 1, &lte, &rssi) != 0);
	assert(x55_sim_decode_strength(duplicate, sizeof(duplicate), &lte, &rssi) != 0);
	assert(rssi.dbm == -90 && rssi.radio == 8);
	assert(x55_sim_decode_strength(unavailable, sizeof(unavailable), &lte, &rssi) == 0 && rssi.radio == 0);
	assert(x55_sim_decode_strength(no_radio, sizeof(no_radio), &lte, &rssi) == 0 && rssi.radio == 0);
	assert(x55_sim_decode_strength(reply, 7, &lte, &rssi) == 0 && rssi.radio == 0);
}

static void
test_secondary_gw(void)
{
	struct sdx55_cell_status cards = {
		.cards = 2, .present_cards = 2,
		.slots = {
			{.card_state = 1, .applications = 1,
			    .app = {{.type = 2, .state = 7, .pin1_state = 2}}},
			{.card_state = 1, .applications = 1,
			    .app = {{.type = 2, .state = 1, .aid_length = 1, .aid = {0xa0}}}},
		},
		.gw = {{.slot = 0, .app_type = 2}, {.slot = UINT8_MAX}},
	};
	unsigned slot = 0;
	uint8_t request[18];
	const struct sdx55_uim_app *app = sdx55_uim_secondary_app(&cards, &slot);
	assert(app == &cards.slots[1].app[0] && slot == 2);
	assert(sdx55_uim_activate_gw(9, 2, slot, app, request, sizeof(request)) == sizeof(request));
	assert(request[3] == 0x38 && request[5] == 11 &&
	    request[7] == 1 && request[10] == 2 && request[11] == 1 &&
	    request[12] == 0x10 && request[15] == 2 && request[16] == 1);
	assert(sdx55_uim_activate_gw(9, 2, slot, app, request, sizeof(request) - 1) == 0);
	assert(sdx55_uim_activate_gw(9, 2, 0, app, request, sizeof(request)) == 0);
	assert(sdx55_uim_activate_gw(9, 1, slot, app, request, sizeof(request)) == 0);
	assert(sdx55_uim_activate_gw(9, 2, slot, NULL, request, sizeof(request)) == 0);
	const uint8_t reply[] = {2, 9, 0, 0x38, 0, 7, 0, 2, 4, 0, 0, 0, 0, 0};
	uint16_t error = 1;
	assert(sdx55_cell_body(SDX55_UIM_PROVISION, 9, reply, sizeof(reply), &error) == 0 && error == 0);
	assert(sdx55_cell_body(SDX55_UIM_PROVISION, 9, reply, sizeof(reply) - 1, &error) == EINVAL);

	cards.gw[1].slot = 1;
	assert(!sdx55_uim_secondary_app(&cards, &slot));
	cards.gw[1].slot = UINT8_MAX;
	cards.slots[1].app[0].pin1_state = 1;
	assert(!sdx55_uim_secondary_app(&cards, &slot));
	cards.slots[1].app[0].pin1_state = 0;
	cards.slots[1].app[1] = cards.slots[1].app[0];
	cards.slots[1].applications = 2;
	assert(!sdx55_uim_secondary_app(&cards, &slot));
	cards.slots[1].applications = 1;
	cards.slots[0].app[0].state = 2;
	assert(!sdx55_uim_secondary_app(&cards, &slot));
}

static void
test_dsd_binding(void)
{
	const uint8_t expected[] = {0, 9, 0, 0x27, 0, 7, 0, 1, 4, 0, 2, 0, 0, 0};
	uint8_t request[sizeof(expected)];
	assert(sdx55_dsd_bind_request(9, 2, request, sizeof(request)) == sizeof(request));
	for (unsigned i = 0; i < sizeof(expected); i++) assert(request[i] == expected[i]);
	assert(sdx55_dsd_bind_request(9, 1, request, sizeof(request)) == sizeof(request) && request[10] == 1);
	assert(sdx55_dsd_bind_request(9, 0, request, sizeof(request)) == 0);
	assert(sdx55_dsd_bind_request(9, 2, request, sizeof(request) - 1) == 0);
	assert(sdx55_cell_empty_request(SDX55_DSD_GET_SYSTEM_STATUS, 10, request, sizeof(request)) == 7);
	assert(request[3] == 0x24 && request[5] == 0);

	uint8_t reply[] = {2, 9, 0, 0x27, 0, 7, 0, 2, 4, 0, 0, 0, 0, 0};
	uint16_t error = 1;
	assert(sdx55_cell_body(SDX55_DSD_BIND_SUBSCRIPTION, 9, reply, sizeof(reply), &error) == 0 && error == 0);
	assert(sdx55_cell_body(SDX55_DSD_BIND_SUBSCRIPTION, 8, reply, sizeof(reply), &error) == EINVAL);
	assert(sdx55_cell_body(SDX55_DSD_BIND_SUBSCRIPTION, 9, reply, sizeof(reply) - 1, &error) == EINVAL);
	reply[10] = 1;
	reply[12] = 74;
	assert(sdx55_cell_body(SDX55_DSD_BIND_SUBSCRIPTION, 9, reply, sizeof(reply), &error) == EIO && error == 74);

	const uint8_t status[] = {2, 10, 0, 0x24, 0, 11, 0, 2, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, 0};
	assert(sdx55_cell_body(SDX55_DSD_GET_SYSTEM_STATUS, 10, status, sizeof(status), &error) == 0 && error == 0);
	assert(sdx55_cell_body(SDX55_DSD_BIND_SUBSCRIPTION, 10, status, sizeof(status), &error) == EINVAL);
}

static void
test_nas_indication(void)
{
	uint8_t report[] = {4, 1, 0, 0x4e, 0, 4, 0, 0x21, 1, 0, 0};
	assert(sdx55_nas_network_indication(report, sizeof(report)));
	assert(!sdx55_nas_network_indication(report, sizeof(report) - 1));
	report[3] = 0x24;
	assert(sdx55_nas_network_indication(report, sizeof(report)));
	report[0] = 2;
	assert(!sdx55_nas_network_indication(report, sizeof(report)));
}

static void
test_nas_binding(void)
{
	const uint8_t second[] = {0, 9, 0, 0x45, 0, 4, 0, 1, 1, 0, 1};
	uint8_t request[sizeof(second)];

	assert(sdx55_cell_bind_request(SDX55_NAS_BIND_SUBSCRIPTION, 9, 2, request, sizeof(request)) ==
	    sizeof(second));
	for (unsigned i = 0; i < sizeof(second); i++)
		assert(request[i] == second[i]);
}

int
main(void)
{
	test_card_status();
	test_secondary_gw();
	test_dsd_binding();
	test_nas_indication();
	test_signal_info();
	test_lte_strength();
	test_standby_strength();
	test_nas_binding();
	return 0;
}
