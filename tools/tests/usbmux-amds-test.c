/* AMDS control and descriptor checks derived from printlndarling/hakios-thyme 464ea40. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "hakios.dwc3.c"

static uint8_t dma[DWC3_DMA_BYTES] __attribute__((aligned(DWC3_DMA_ALIGNMENT)));
static struct dwc3 controller;

static uint32_t
read32(void *context, uint32_t reg)
{
	(void)context;
	switch (reg) {
	case DWC3_GSNPSID: return 0x55330000;
	case DWC3_GHWPARAMS1: return 1u << 15;
	case DWC3_GHWPARAMS3: return 6u << 12 | 3u << 18;
	case DWC3_DSTS: return DWC3_DSTS_DEVCTRLHLT;
	default: return 0;
	}
}

static void write32(void *context, uint32_t reg, uint32_t value)
{
	(void)context;
	(void)reg;
	(void)value;
}

static void delay_us(void *context, uint32_t usec)
{
	(void)context;
	(void)usec;
}

static void dma_sync(void *context, void *cpu, size_t bytes, enum dwc3_sync_direction direction)
{
	(void)context;
	(void)cpu;
	(void)bytes;
	(void)direction;
}

static void barrier(void *context)
{
	(void)context;
}

static void
setup(const uint8_t request[8])
{
	/* A completed setup transfer releases EP0 before dispatch. */
	controller.active[0] = 0;
	memcpy(buffer(&controller, 0), request, 8);
	assert(setup_request(&controller) == 0);
}

int
main(void)
{
	const struct dwc3_platform platform = {
		.read32 = read32, .write32 = write32, .delay_us = delay_us, .dma_sync = dma_sync, .barrier = barrier,
	};
	struct dwc3_identity identity = {
		.vid = 0x05ac, .pid = 0x12a8, .manufacturer = "Apple Inc.", .product = "iPhone",
		.serial = "0000000000000000000000000000000000000000", .mux = DWC3_AMDS, .bcd_device = 0x1006,
	};
	const uint8_t mux_mode[8] = { 0xc0, 0x52, 0, 0, 0, 0, 1, 0 };
	const uint8_t charge[8] = { 0x40, 0x40, 0, 0, 0, 0, 0, 0 };
	const uint8_t charge_with_data[8] = { 0x40, 0x40, 0, 0, 0, 0, 1, 0 };
	const uint8_t os_string[8] = { 0x80, 6, 0xee, 3, 9, 4, 18, 0 };
	size_t length;

	assert(dwc3_init(&controller, sizeof(controller), &platform, &identity, dma, 0, sizeof(dma)) == 0);
	const uint8_t *device = dwc3_descriptor(&controller, 1, 0, 0, &length);
	assert(length == 18 && device[8] == 0xac && device[9] == 5 && device[10] == 0xa8 && device[11] == 0x12);
	const uint8_t *config = dwc3_descriptor(&controller, 2, 0, 0, &length);
	assert(length == 41 && config[7] == 0xc0 && config[8] == 250);
	assert(config[23] == 0xff && config[24] == 0xfe && config[25] == 2);
	setup(mux_mode);
	assert(controller.control_state == CTRL_IN_WAIT && controller.control_length == 1);
	assert(buffer(&controller, 1)[0] == 1);
	setup(charge);
	assert(controller.control_state == CTRL_STATUS_IN_WAIT && controller.control_length == 0);
	setup(charge_with_data);
	assert(controller.control_state == CTRL_SETUP);
	setup(os_string);
	assert(controller.control_state == CTRL_SETUP);

	identity.mux = 1;
	assert(dwc3_init(&controller, sizeof(controller), &platform, &identity, dma, 0, sizeof(dma)) == 0);
	setup(mux_mode);
	assert(controller.control_state == CTRL_SETUP);
	setup(charge);
	assert(controller.control_state == CTRL_SETUP);
	puts("Munch AMDS descriptor and control replay passed");
	return 0;
}
