/* Ported from xiongnemo/hakios-alioth 68a17ba (devices/redmi-k40/overlays/xnu/files/bsd/dev/umi_bluetooth.c), APSL 2.0. */
/*
 * QCA6390 Bluetooth on munch. The E404 device tree puts it on QUP0 SE6
 * (Android /dev/ttyHS0). Wi-Fi already votes for the shared power rails.
 * munch_bt=1 queries the ROM, 2 probes HCI and BLE, and 3 exposes HCI to iOS.
 * munch_bt=4 tests the iOS bridge at 460800 baud after the ROM query.
 */
#include <stdint.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.idle.h>
#include <sys/hakios.version.h>
#include <sys/random.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern kern_return_t thread_terminate(thread_t thread);
extern bool munch_bt_host_start(const uint8_t *address);
extern unsigned munch_bt_read_tx(uint8_t *bytes, bool consume);
extern wait_result_t munch_bt_wait_for_tx(uint32_t idle_ms);
extern void munch_bt_wake_tx(void);
extern void munch_bt_rx_interrupt(void);
extern unsigned munch_bt_h4_length(const uint8_t *bytes, unsigned have);
extern void munch_btsk_deliver(const uint8_t *bytes, unsigned length);
void hakios_munch_bt_radio_ready(void);
void hakios_munch_bt_quiesce(void);
void hakios_munch_bt_stop(void);

#define GCC_PHYS        0x00100000UL
#define TLMM_PHYS       0x0f900000UL
#define UART_PHYS       0x00998000UL
#define GCC_M_AHB       0x17004
#define GCC_S_AHB       0x17008
#define GCC_SE6_CBCR    0x1772c
#define GCC_SE6_CMD     0x17730
#define GCC_SE6_CFG     0x17734
#define GCC_SE6_M       0x17738
#define GCC_SE6_N       0x1773c
#define GCC_SE6_D       0x17740
#define GCC_SE6_DFS     0x17744
#define GCC_SE6_PERF_CFG 0x1774c
#define GCC_SE6_PERF_M  0x1778c
#define GCC_SE6_PERF_N  0x177cc
#define GCC_AP_VOTE     0x52008
#define SE6_VOTE        (1u << 16)
#define CLK_OFF         (1u << 31)
#define CLK_HW_GATE     (1u << 1)

#define GPIO_CFG(pin)   (0x1000 * (pin))
#define GPIO_IO(pin)    (GPIO_CFG(pin) + 4)
#define GPIO_OUTPUT     (1u << 9)
#define GPIO_QUP6       (1u << 2)
#define WLAN_EN         20
#define BT_EN           21
#define SW_CTRL         124

#define GENI_STATUS     0x040
#define GENI_ACTIVE     ((1u << 12) | 1u)
#define GENI_M_CLOCK    0x048
#define GENI_S_CLOCK    0x04c
#define GENI_IF_DISABLE 0x064
#define GENI_PROTOCOL   0x068
#define GENI_CLK_SEL    0x07c
#define GENI_M_CMD      0x600
#define GENI_M_CTRL     0x604
#define GENI_M_IRQ      0x610
#define GENI_M_CLEAR    0x618
#define GENI_S_CMD      0x630
#define GENI_S_CTRL     0x634
#define GENI_S_IRQ      0x640
#define GENI_S_CLEAR    0x648
#define GENI_TX_FIFO    0x700
#define GENI_RX_FIFO    0x780
#define GENI_TX_STATUS  0x800
#define GENI_RX_STATUS  0x804
#define GENI_RX_RFR_WATERMARK 0x814
#define GENI_IOS        0x908
#define GENI_HW_PARAM_0 0xe24
#define GENI_HW_PARAM_1 0xe28
#define GENI_ABORT      (1u << 1)
#define UART_TX_LEN     0x270
#define UART_SAMPLE_HZ  (115200u * 16)
#define QCA_EDL         0xfc00
#define QCA_SET_BAUD    0xfc48
#define QCA_BAUD_460800 7
#define QCA_VERSION     0x19
#define QCA_TLV         0x1e
#define QCA_SEGMENT     243
#define QCA_IBS_WAKE_ACK 0xfc
#define QCA_IBS_WAKE_IND 0xfd
#define QCA_IBS_SLEEP_IND 0xfe
#define H4_FRAME_MAX    2048
#define HCI_READ_SUPPORTED_COMMANDS 0x1002
#define HCI_SET_EVENT_MASK 0x0c01
#define HCI_WRITE_ERRONEOUS_REPORTING 0x0c5b
#define HCI_ERRONEOUS_REPORTING_BIT 147
#define HCI_LE_SET_EVENT_MASK 0x2001
#define HCI_LE_READ_LOCAL_FEATURES 0x2003
#define HCI_LE_SET_SCAN_PARAMETERS 0x200b
#define HCI_LE_SET_SCAN_ENABLE 0x200c
#define HCI_LE_READ_PERIODIC_LIST_SIZE 0x204a

static vm_offset_t gcc, tlmm, uart;
static const unsigned bt_pins[] = { 16, 17, 18, 19, BT_EN, SW_CTRL };
static const unsigned rcg_offsets[] = { GCC_SE6_M, GCC_SE6_N, GCC_SE6_D, GCC_SE6_CFG };
static uint32_t saved_rcg[sizeof(rcg_offsets) / sizeof(rcg_offsets[0])];
static bool rcg_changed, vote_added;
static uint32_t clock_level, clock_divider;
static uint32_t rx_word;
static unsigned rx_left, probe_level;
static unsigned rx_bytes, rx_wake, rx_sleep, rx_wake_ack;
static uint8_t bt_address[6];
static bool bt_powered, bt_stopping, bt_worker_active;
static bool emulate_sco_reporting;
static uint32_t bt_idle_ms;
static uint32_t bt_rx_flow;
static bool bt_peer_asleep;

static void
bt_log(const char *format, ...) __printflike(1, 2);

static void
bt_log(const char *format, ...)
{
	char line[192];
	va_list args;

	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	for (const char *p = line; *p != '\0'; p++) {
		loader_log_putc(*p);
	}
	printf("%s", line);
}

static uint32_t
rd(vm_offset_t base, unsigned offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static void
wr(vm_offset_t base, unsigned offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool
wait_reg(vm_offset_t base, unsigned offset, uint32_t mask, uint32_t value, unsigned timeout_ms)
{
	uint64_t deadline;

	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &deadline);
	do {
		if ((rd(base, offset) & mask) == value) {
			return true;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	} while (mach_absolute_time() < deadline);
	return false;
}

static uint32_t
dfs_rate(unsigned level)
{
	static const uint32_t parent[] = { 19200000, 600000000, 0, 0, 0, 0, 300000000, 0 };
	uint32_t cfg = rd(gcc, GCC_SE6_PERF_CFG + 4 * level);
	uint32_t div = cfg & 31;
	uint64_t hz = parent[(cfg >> 8) & 7];

	if (div != 0) {
		hz = hz * 2 / (div + 1);
	}
	if (cfg & (3u << 12)) {
		uint32_t m = rd(gcc, GCC_SE6_PERF_M + 4 * level) & 0xffff;
		uint32_t n = (~rd(gcc, GCC_SE6_PERF_N + 4 * level) & 0xffff) + m;
		hz = n != 0 ? hz * m / n : 0;
	}
	return (uint32_t)hz;
}

static bool
clock_start(void)
{
	bt_log("munch-bt: checking SE6 clock ownership\n");
	if ((rd(gcc, GCC_M_AHB) & CLK_OFF) ||
	    (rd(gcc, GCC_S_AHB) & (CLK_OFF | CLK_HW_GATE)) == CLK_OFF ||
	    (rd(gcc, GCC_AP_VOTE) & SE6_VOTE)) {
		bt_log("munch-bt: SE6 ownership blocked: M_AHB=%#x S_AHB=%#x AP vote=%u\n",
		    rd(gcc, GCC_M_AHB), rd(gcc, GCC_S_AHB), !!(rd(gcc, GCC_AP_VOTE) & SE6_VOTE));
		return false;
	}
	if (rd(gcc, GCC_SE6_DFS) & 1) {
		for (unsigned i = 0; i < 8; i++) {
			uint32_t hz = dfs_rate(i);
			if (hz != 0 && hz % UART_SAMPLE_HZ == 0) {
				clock_level = i;
				clock_divider = hz / UART_SAMPLE_HZ;
				break;
			}
		}
		if (clock_divider == 0) {
			bt_log("munch-bt: no SE6 DFS preset for 115200 baud\n");
			return false;
		}
	} else {
		bt_log("munch-bt: selecting the XO clock for SE6\n");
		for (unsigned i = 0; i < sizeof(rcg_offsets) / sizeof(rcg_offsets[0]); i++) {
			saved_rcg[i] = rd(gcc, rcg_offsets[i]);
		}
		rcg_changed = true;
		/* 19.2 MHz XO * 48/125 = 7.3728 MHz, divided by 4 for 16x sampling. */
		wr(gcc, GCC_SE6_M, 48);
		wr(gcc, GCC_SE6_N, ~(125u - 48u) & 0xffff);
		wr(gcc, GCC_SE6_D, ~125u & 0xffff);
		wr(gcc, GCC_SE6_CFG, (saved_rcg[3] & ~0x371fu) | 0x2001);
		wr(gcc, GCC_SE6_CMD, rd(gcc, GCC_SE6_CMD) | 1);
		if (!wait_reg(gcc, GCC_SE6_CMD, 1, 0, 5)) {
			return false;
		}
		clock_divider = 4;
	}
	bt_log("munch-bt: voting for the SE6 clock\n");
	wr(gcc, GCC_AP_VOTE, rd(gcc, GCC_AP_VOTE) | SE6_VOTE);
	vote_added = true;
	return wait_reg(gcc, GCC_SE6_CBCR, CLK_OFF, 0, 10);
}

static void
clock_stop(void)
{
	if (vote_added) {
		wr(gcc, GCC_AP_VOTE, rd(gcc, GCC_AP_VOTE) & ~SE6_VOTE);
	}
	if (rcg_changed) {
		for (unsigned i = 0; i < sizeof(rcg_offsets) / sizeof(rcg_offsets[0]); i++) {
			wr(gcc, rcg_offsets[i], saved_rcg[i]);
		}
		wr(gcc, GCC_SE6_CMD, rd(gcc, GCC_SE6_CMD) | 1);
		(void)wait_reg(gcc, GCC_SE6_CMD, 1, 0, 5);
	}
}

static void
uart_setup(void)
{
	const uint32_t clock = (clock_divider << 4) | 1;

	bt_log("munch-bt: configuring GENI IO defaults\n");
	wr(uart, 0x028, rd(uart, 0x028) | 0x7f);    /* internal clock gating */
	wr(uart, 0x024, 0x7f);                     /* default IO levels */
	wr(uart, 0x020, 1);
	bt_log("munch-bt: configuring GENI packing and framing\n");
	wr(uart, 0x258, rd(uart, 0x258) & ~1u);     /* FIFO mode */
	wr(uart, 0x254, 0);
	/* Four 8-bit characters per FIFO word, low byte first. */
	wr(uart, 0x260, 0x4380e);
	wr(uart, 0x264, 0xc3e0e);
	wr(uart, 0x284, 0x4380e);
	wr(uart, 0x288, 0xc3e0e);
	wr(uart, 0x22c, 0);                        /* no loopback */
	wr(uart, 0x25c, 0);                        /* hardware CTS, no parity */
	wr(uart, 0x268, 8);
	wr(uart, 0x26c, 0);                        /* one stop bit */
	wr(uart, 0x280, 0);
	wr(uart, 0x28c, 8);
	wr(uart, 0x294, 160);                      /* RX stale count */
	wr(uart, 0x2a4, 0);
	wr(uart, 0x2a8, 0);
	wr(uart, 0x2ac, 0);                        /* hardware RTS */
	bt_log("munch-bt: programming UART serial clocks\n");
	wr(uart, GENI_CLK_SEL, clock_level);
	wr(uart, GENI_M_CLOCK, clock);
	wr(uart, GENI_S_CLOCK, clock);
	wr(uart, GENI_M_CLEAR, UINT32_MAX);
	wr(uart, GENI_S_CLEAR, UINT32_MAX);
	bt_log("munch-bt: starting the GENI receiver\n");
	wr(uart, GENI_S_CMD, (1u << 27) | (1u << 7)); /* START_READ, RFR_OPEN */
}

static bool
uart_send(const uint8_t *bytes, unsigned length)
{
	unsigned depth = (rd(uart, GENI_HW_PARAM_0) >> 16) & 0x3f;
	unsigned timeout_ms = 50 + length / 10;
	uint64_t deadline;

	if (depth == 0 || __atomic_load_n(&bt_stopping, __ATOMIC_ACQUIRE)) {
		return false;
	}
	wr(uart, GENI_M_CLEAR, UINT32_MAX);
	wr(uart, UART_TX_LEN, length);
	wr(uart, GENI_M_CMD, 1u << 27);
	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &deadline);
	for (unsigned sent = 0; sent < length;) {
		uint32_t word = 0;
		while ((rd(uart, GENI_TX_STATUS) & 0x0fffffff) >= depth) {
			if (mach_absolute_time() >= deadline || __atomic_load_n(&bt_stopping, __ATOMIC_ACQUIRE)) {
				return false;
			}
			delay_for_interval(50, NSEC_PER_USEC);
		}
		for (unsigned shift = 0; shift < 32 && sent < length; shift += 8) {
			word |= (uint32_t)bytes[sent++] << shift;
		}
		wr(uart, GENI_TX_FIFO, word);
	}
	return wait_reg(uart, GENI_M_IRQ, 1, 1, timeout_ms);
}

static bool
uart_read_byte(uint64_t deadline, uint8_t *byte)
{
	while (rx_left == 0) {
		uint32_t status = rd(uart, GENI_RX_STATUS);
		unsigned words = status & 0x1ffffff;
		if (words != 0) {
			rx_left = (words == 1 && (status >> 31)) ? (status >> 28) & 7 : 4;
			if (rx_left == 0 || rx_left > 4) {
				rx_left = 4;
			}
			rx_word = rd(uart, GENI_RX_FIFO);
			break;
		}
		if (mach_absolute_time() >= deadline || __atomic_load_n(&bt_stopping, __ATOMIC_ACQUIRE)) {
			return false;
		}
		delay_for_interval(50, NSEC_PER_USEC);
	}
	*byte = (uint8_t)rx_word;
	rx_word >>= 8;
	rx_left--;
	rx_bytes++;
	return true;
}

struct hci_event {
	uint8_t code, length;
	uint8_t data[255];
};

static bool
read_event(uint64_t deadline, struct hci_event *event)
{
	static const uint8_t wake_ack = QCA_IBS_WAKE_ACK;
	static uint8_t packet[3 + 255];
	static unsigned have, wanted;
	uint8_t byte;

	/* A scan deadline may fall inside a packet. Keep its prefix for the next command. */
	while (mach_absolute_time() < deadline) {
		if (!uart_read_byte(deadline, &byte)) {
			return false;
		}
		if (have == 0) {
			if (byte != 4) {
				if (byte == QCA_IBS_WAKE_IND) {
					bt_peer_asleep = false;
					rx_wake++;
					if (!uart_send(&wake_ack, 1)) {
						return false;
					}
				}
				if (byte == QCA_IBS_SLEEP_IND) {
					bt_peer_asleep = true;
					rx_sleep++;
				}
				rx_wake_ack += byte == QCA_IBS_WAKE_ACK;
				if (event == NULL && byte == QCA_IBS_WAKE_ACK) {
					return true;
				}
				continue;
			}
			bt_peer_asleep = false;
			wanted = 3;
		}
		packet[have++] = byte;
		if (have == 3) {
			wanted += packet[2];
		}
		if (have == wanted) {
			have = 0;
			if (event == NULL) {
				continue;
			}
			event->code = packet[1];
			event->length = packet[2];
			memcpy(event->data, packet + 3, event->length);
			return true;
		}
	}
	return false;
}

static uint16_t
read_le16(const uint8_t *p)
{
	return p[0] | ((uint16_t)p[1] << 8);
}

static bool
hci_command(uint16_t opcode, const uint8_t *parameters, uint8_t length, struct hci_event *reply)
{
	uint8_t packet[4 + 255] = { 1, (uint8_t)opcode, (uint8_t)(opcode >> 8), length };
	uint64_t deadline;

	if (length != 0) {
		memcpy(packet + 4, parameters, length);
	}
	if (!uart_send(packet, 4 + length)) {
		bt_log("munch-bt: command %#x TX timeout, IOS=%#x IRQ=%#x\n", opcode, rd(uart, GENI_IOS), rd(uart, GENI_M_IRQ));
		return false;
	}
	if (reply == NULL) {
		return true;
	}
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
	while (read_event(deadline, reply)) {
		if (reply->code == 0x0e && reply->length >= 4 && read_le16(reply->data + 1) == opcode) {
			if (reply->data[3] != 0) {
				bt_log("munch-bt: command %#x returned status %#x\n", opcode, reply->data[3]);
				return false;
			}
			return true;
		}
	}
	bt_log("munch-bt: command %#x RX timeout, IOS=%#x IRQ=%#x\n", opcode, rd(uart, GENI_IOS), rd(uart, GENI_S_IRQ));
	return false;
}

static bool
switch_operating_baud(void)
{
	const uint8_t baud = QCA_BAUD_460800;

	/* The existing serial clock is exact at 4x baud with one quarter of the divider. */
	if (clock_divider < 4 || clock_divider % 4 != 0) {
		bt_log("munch-bt: SE6 clock cannot divide exactly to 460800 baud\n");
		return false;
	}
	if (!hci_command(QCA_SET_BAUD, &baud, sizeof(baud), NULL)) {
		return false;
	}
	/* The controller switches after receiving the command at the ROM's rate. */
	delay_for_interval(300, NSEC_PER_MSEC);
	wr(uart, GENI_S_CTRL, GENI_ABORT);
	if (!wait_reg(uart, GENI_STATUS, GENI_ACTIVE, 0, 10)) {
		bt_log("munch-bt: SE6 did not stop before the baud switch\n");
		return false;
	}
	uint32_t clock = ((clock_divider / 4) << 4) | 1;
	rx_left = 0;
	wr(uart, GENI_M_CLOCK, clock);
	wr(uart, GENI_S_CLOCK, clock);
	wr(uart, GENI_M_CLEAR, UINT32_MAX);
	wr(uart, GENI_S_CLEAR, UINT32_MAX);
	wr(uart, GENI_S_CMD, (1u << 27) | (1u << 7));
	const uint8_t version = QCA_VERSION;
	struct hci_event event;
	if (!hci_command(QCA_EDL, &version, sizeof(version), &event) ||
	    event.length != 18 || event.data[4] != QCA_VERSION) {
		return false;
	}
	bt_log("munch-bt: controller confirmed at 460800 baud\n");
	return true;
}

static bool
send_tlv(const uint8_t *image, size_t size, bool skip)
{
	uint8_t data[2 + QCA_SEGMENT] = { QCA_TLV };
	struct hci_event reply;

	for (size_t offset = 0; offset < size;) {
		size_t count = size - offset;
		if (count > QCA_SEGMENT) {
			count = QCA_SEGMENT;
		}
		data[1] = (uint8_t)count;
		memcpy(data + 2, image + offset, count);
		bool ack = !skip || offset + count == size;
		if (!hci_command(QCA_EDL, data, (uint8_t)(count + 2), ack ? &reply : NULL) ||
		    (ack && (reply.length != 5 || reply.data[4] != QCA_TLV))) {
			bt_log("munch-bt: TLV transfer stopped at byte %lu of %lu\n", (unsigned long)offset, (unsigned long)size);
			return false;
		}
		offset += count;
	}
	return true;
}

static size_t
tlv_length(const uint8_t *data)
{
	return data[1] | ((size_t)data[2] << 8) | ((size_t)data[3] << 16);
}

static bool
prepare_nvm(uint8_t *nvm, size_t size)
{
	bool address = false, transport = false;

	if (size < 4 || nvm[0] != 2 || tlv_length(nvm) != size - 4) {
		return false;
	}
	for (size_t offset = 4; offset < size;) {
		if (size - offset < 12) {
			return false;
		}
		uint16_t id = read_le16(nvm + offset);
		uint16_t length = read_le16(nvm + offset + 2);
		offset += 12;
		if (length > size - offset) {
			return false;
		}
		uint8_t *tag = nvm + offset;
		if (id == 2 && length == 6) {
			read_random(tag, 6);
			tag[5] = (tag[5] | 2) & ~1u;  /* local unicast address, HCI byte order */
			memcpy(bt_address, tag, sizeof(bt_address));
			address = true;
		} else if (id == 17 && length >= 3) {
			if (bt_idle_ms != 0) {
				tag[0] |= 0x80u;         /* enable in-band sleep for the iOS bridge */
			} else {
				tag[0] &= ~0x80u;        /* keep in-band sleep disabled for baseline polling */
			}
			tag[1] = probe_level == 4 ? QCA_BAUD_460800 : 0;
			transport = true;
		} else if (id == 27 && length != 0) {
			tag[0] = (tag[0] & ~1u) | (bt_idle_ms != 0); /* controller deep sleep */
		}
		offset += length;
	}
	return address && transport;
}

static bool
load_firmware(uint16_t product, uint16_t rom)
{
	uint64_t patch_size, nvm_size;
	const uint8_t *patch = hakios_image_file("fw", "htbtfw20.tlv", &patch_size, NULL);
	const uint8_t *original = hakios_image_file("fw", "htnv20.bin", &nvm_size, NULL);

	if (patch == NULL || original == NULL || patch_size < 28 || patch_size > (1u << 20) ||
	    nvm_size < 4 || nvm_size > (1u << 16) || patch[0] != 1 ||
	    tlv_length(patch) != patch_size - 4 || read_le16(patch + 16) != product ||
	    read_le16(patch + 18) != rom || (patch[14] != 0 && patch[14] != 3)) {
		bt_log("munch-bt: missing or incompatible htbtfw20.tlv / htnv20.bin\n");
		return false;
	}
	uint8_t *nvm = kalloc_data((size_t)nvm_size, Z_WAITOK);
	if (nvm == NULL) {
		return false;
	}
	memcpy(nvm, original, (size_t)nvm_size);
	bool ok = false;
	if (prepare_nvm(nvm, (size_t)nvm_size)) {
		bt_log("munch-bt: downloading Bluetooth patch and board configuration at %u baud\n",
		    probe_level == 4 ? 460800 : 115200);
		if (send_tlv(patch, (size_t)patch_size, patch[14] == 3)) {
			delay_for_interval(10, NSEC_PER_MSEC);
			ok = send_tlv(nvm, (size_t)nvm_size, false);
		}
	} else {
		bt_log("munch-bt: Bluetooth NVM tags invalid\n");
	}
	kfree_data(nvm, (size_t)nvm_size);
	return ok;
}

static void
apple_vendor_command(const uint8_t *packet, unsigned length)
{
	uint8_t reply[7 + 64] = { 4, 0x0e, 4, 1, packet[1], packet[2], 0 };
	uint16_t opcode = read_le16(packet + 1);
	unsigned extra = 0;

	/* Reply to the Broadcom setup queries that iOS 16.5 uses on H4BC.
	 * Qualcomm vendor opcodes share this range and must stay on the boot path. */
	switch (opcode) {
	case 0xfce9: case 0xfd47: case 0xfd4e:
		break;
	case 0xfd48:
		extra = 1;
		break;
	case 0xfd1b:
		if (length > 4 && packet[4] == 0x51) {
			extra = 64;
			reply[7] = 0x51;
		} else {
			reply[6] = 1;
		}
		break;
	case 0xfce2:
		if (length > 4 && (packet[4] == 0x15 || packet[4] == 0x36)) {
			extra = 16;
		} else if (length <= 4 || (packet[4] != 0x0b && packet[4] != 0x1c && packet[4] != 0x26)) {
			reply[6] = 1;
		}
		break;
	default:
		reply[6] = 1;
		break;
	}
	reply[2] += extra;
	munch_btsk_deliver(reply, 7 + extra);
	bt_log("munch-bt: Apple vendor command %#x status %#x\n", opcode, reply[6]);
}

/*
 * The connection trace: what a pairing or connection does, without any address, key or name -- the commands iOS
 * sends for it, the events back, and SMP's own codes on LE links. Up to BT_CONN_TRACE_LINES lines a boot.
 */
#define BT_CONN_TRACE_LINES 400u
static unsigned bt_conn_lines;

static void
bt_conn_command(uint16_t opcode, const uint8_t *packet, unsigned length)
{
	switch (opcode) {
	case 0x0405: case 0x0406: case 0x0408: case 0x0409: case 0x040a: case 0x040b: case 0x040c: case 0x040d:
	case 0x040e: case 0x0411: case 0x0413: case 0x0419: case 0x042b: case 0x042c: case 0x042d: case 0x0434:
	case 0x200d: case 0x200e: case 0x2016: case 0x2019: case 0x201a: case 0x201b: case 0x2043:
		break;
	default:
		return;
	}
	if (bt_conn_lines++ < BT_CONN_TRACE_LINES) {
		/* Disconnect carries its reason after the handle; the others' parameters are addresses or keys. */
		if (opcode == 0x0406 && length >= 7) {
			bt_log("munch-bt: conn: iOS command 0x406 (Disconnect) reason %#x\n", packet[6]);
		} else {
			bt_log("munch-bt: conn: iOS command %#x\n", opcode);
		}
	}
}

/* SMP's code, and only the bytes that are not key material: the reason of Pairing Failed, the IO capability of a
 * Pairing Request or Response. */
static void
bt_conn_smp(const char *from, const uint8_t *smp)
{
	if (smp[0] == 0x05) {
		bt_log("munch-bt: conn: SMP from %s: Pairing Failed, reason %#x\n", from, smp[1]);
	} else if (smp[0] == 0x01 || smp[0] == 0x02) {
		bt_log("munch-bt: conn: SMP from %s: Pairing %s, IO capability %#x\n", from,
		    smp[0] == 0x01 ? "Request" : "Response", smp[1]);
	} else {
		bt_log("munch-bt: conn: SMP from %s: code %#x\n", from, smp[0]);
	}
}

static void
bt_conn_event(const uint8_t *packet, unsigned length)
{
	if (bt_conn_lines >= BT_CONN_TRACE_LINES) {
		return;
	}
	if (packet[0] == 2 && length >= 11) {
		/* ACL: L2CAP channel 6 is LE SMP; say its code and, for Pairing Failed, the reason. */
		uint16_t cid = read_le16(packet + 7);

		if (cid == 0x0006) {
			bt_conn_lines++;
			bt_conn_smp("the device", packet + 9);
		}
		return;
	}
	if (packet[0] != 4 || length < 4) {
		return;
	}
	uint8_t event = packet[1];

	switch (event) {
	case 0x03: case 0x05: case 0x06: case 0x08: case 0x16: case 0x17: case 0x18: case 0x31: case 0x32:
	case 0x33: case 0x34: case 0x36: case 0x30:
		bt_conn_lines++;
		/* Every one of these starts with a status (or the first byte of an address for the requests, not said). */
		if (event == 0x05 && length >= 7) {
			bt_log("munch-bt: conn: event Disconnection Complete status %#x reason %#x\n", packet[3], packet[6]);
		} else if (event == 0x03 || event == 0x06 || event == 0x08 || event == 0x36 || event == 0x30) {
			bt_log("munch-bt: conn: event %#x status %#x\n", event, packet[3]);
		} else {
			bt_log("munch-bt: conn: event %#x\n", event);
		}
		break;
	case 0x0f:
		if (length >= 7) {
			uint16_t opcode = read_le16(packet + 5);

			if ((opcode >> 8) == 0x04 || opcode == 0x200d || opcode == 0x2043 || opcode == 0x2019 ||
			    opcode == 0x2016) {
				bt_conn_lines++;
				bt_log("munch-bt: conn: command status %#x for %#x\n", packet[3], opcode);
			}
		}
		break;
	case 0x3e:
		if (length >= 5 && (packet[3] == 0x01 || packet[3] == 0x0a || packet[3] == 0x04 || packet[3] == 0x05)) {
			bt_conn_lines++;
			bt_log("munch-bt: conn: LE event %#x status/first %#x\n", packet[3], packet[4]);
		}
		break;
	default:
		break;
	}
}

static void
deliver_hci_reply(uint8_t *packet, unsigned length)
{
	static unsigned replies_logged;
	static unsigned adv_events;

	bt_conn_event(packet, length);

	if (length >= 5 && packet[0] == 4 && packet[1] == 0x3e && packet[3] == 0x02) {
		if (++adv_events <= 3 || adv_events % 32 == 0) {
			bt_log("munch-bt: controller LE advertising event %u, reports=%u\n", adv_events, packet[4]);
		}
	}

	if (length >= 7 && packet[0] == 4 && (packet[1] == 0x0e || packet[1] == 0x0f)) {
		bool complete = packet[1] == 0x0e;
		uint16_t opcode = read_le16(packet + (complete ? 4 : 5));
		uint8_t status = packet[complete ? 6 : 3];

		if (complete && status == 0 && opcode == HCI_READ_SUPPORTED_COMMANDS && length == 7 + 64) {
			uint8_t *octet = &packet[7 + HCI_ERRONEOUS_REPORTING_BIT / 8];
			const uint8_t bit = 1u << (HCI_ERRONEOUS_REPORTING_BIT % 8);

			/* iOS refuses to start unless it can configure this optional SCO command. */
			emulate_sco_reporting = (*octet & bit) == 0;
			*octet |= bit;

			/* iOS uses legacy scanning on H4BC. Keep extended advertising
			 * commands out of that HCI session, including periodic list queries. */
			uint8_t *commands = packet + 7;
			commands[36] &= 0x01; /* Bits 289–310: extended and periodic advertising/scan. */
			commands[37] = 0;
			commands[38] &= 0x80;
			commands[40] &= 0x1f; /* Bits 325–329: periodic advertising sync. */
			commands[41] &= 0xfc;
		}
		if (complete && status == 0 && opcode == HCI_LE_READ_LOCAL_FEATURES && length == 7 + 8) {
			packet[8] &= (uint8_t)~0x30; /* LE extended and periodic advertising. */
			packet[10] &= (uint8_t)~0x03; /* Periodic advertising sync transfer. */
		}
		/* iOS initializes the optional SCO error-reporting switch even on
		 * controllers that do not implement it. Preserve command credits. */
		if (length == 7 && opcode == HCI_WRITE_ERRONEOUS_REPORTING && (status == 0x01 || status == 0x11)) {
			packet[1] = 0x0e;
			packet[3] = packet[complete ? 3 : 4];
			packet[4] = (uint8_t)opcode;
			packet[5] = (uint8_t)(opcode >> 8);
			packet[6] = 0;
			bt_log("munch-bt: optional SCO reporting %#x unavailable (%#x), acknowledged to iOS\n", opcode, status);
		} else if (replies_logged++ < 48 || status != 0 ||
		    opcode == HCI_LE_SET_SCAN_PARAMETERS || opcode == HCI_LE_SET_SCAN_ENABLE) {
			bt_log("munch-bt: iOS HCI reply %#x status %#x\n", opcode, status);
		}
	}
	munch_btsk_deliver(packet, length);
}

/*
 * bt_irq=1 uses Munch's level-triggered QUP0 SE6 Bluetooth UART interrupt
 * to end the worker's IBS idle wait as soon as the controller sends WAKE_IND.
 * Clear GENI status, arm the TX queue wait, and unmask only for an empty FIFO.
 * After the first IRQ, waits can last up to BT_IRQ_WAIT_MS. Fall back to
 * bt_idle's short polls on repeated misses, an empty IRQ storm, or a first
 * minute with IBS wake indications but no interrupt.
 */
#define BT_IRQ_SPI              639u
#define BT_IRQ_WAIT_MS          1000u
#define BT_IRQ_MISSES           3u
#define BT_IRQ_STORM            200u
#define GENI_M_IRQ_EN           0x614
#define GENI_S_IRQ_EN           0x644
#define GENI_RX_WATERMARK       0x810
#define GENI_S_RX_FIFO_WM       (1u << 26)
#define GENI_S_RX_FIFO_LAST     (1u << 27)
static uint32_t bt_irqs, bt_irq_old_en, bt_irq_old_wm;
static bool bt_irq_on;
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *, uint32_t), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);

/* The UART keeps the level asserted while its RX FIFO holds a word. */
static void
bt_irq_arrived(__unused void *context, __unused uint32_t intid)
{
	gic_v3_spi_mask(BT_IRQ_SPI);
	__atomic_add_fetch(&bt_irqs, 1, __ATOMIC_RELEASE);
	munch_bt_rx_interrupt();
}

static bool
bt_irq_start(vm_offset_t uart)
{
	uint32_t want = 0;

	if (!PE_parse_boot_argn("bt_irq", &want, sizeof(want)) || want == 0) {
		return false;
	}
	__atomic_store_n(&bt_irqs, 0, __ATOMIC_RELAXED);
	bt_irq_old_en = rd(uart, GENI_S_IRQ_EN);
	bt_irq_old_wm = rd(uart, GENI_RX_WATERMARK);
	bt_log("munch-bt: bt_irq: S_IRQ_EN %#x, M_IRQ_EN %#x, RX watermark %#x, RFR watermark %#x, RX FIFO %#x\n",
	    bt_irq_old_en, rd(uart, GENI_M_IRQ_EN), bt_irq_old_wm, rd(uart, GENI_RX_RFR_WATERMARK), rd(uart, GENI_RX_STATUS));
	wr(uart, GENI_RX_WATERMARK, 1);
	wr(uart, GENI_S_IRQ_EN, bt_irq_old_en | GENI_S_RX_FIFO_WM | GENI_S_RX_FIFO_LAST);
	kern_return_t kr = gic_v3_spi_attach(BT_IRQ_SPI, false, bt_irq_arrived, NULL);

	if (kr != KERN_SUCCESS) {
		wr(uart, GENI_S_IRQ_EN, bt_irq_old_en);
		wr(uart, GENI_RX_WATERMARK, bt_irq_old_wm);
		bt_log("munch-bt: bt_irq: INTID %u unavailable (%d), using bt_idle\n", BT_IRQ_SPI, kr);
		return false;
	}
	gic_v3_spi_mask(BT_IRQ_SPI);
	bt_log("munch-bt: bt_irq: INTID %u attached, waits up to %u ms after the first interrupt\n", BT_IRQ_SPI, BT_IRQ_WAIT_MS);
	return true;
}

static void
bt_irq_stop(vm_offset_t uart)
{
	bt_irq_on = false;
	gic_v3_spi_detach(BT_IRQ_SPI);
	wr(uart, GENI_S_IRQ_EN, bt_irq_old_en);
	wr(uart, GENI_RX_WATERMARK, bt_irq_old_wm);
}

static void
bt_irq_give_up(vm_offset_t uart, const char *why, uint32_t what)
{
	if (!bt_irq_on) {
		return;
	}
	bt_irq_stop(uart);
	bt_log("munch-bt: bt_irq: %s (%u, %u interrupts), returning to bt_idle\n", why, what,
	    __atomic_load_n(&bt_irqs, __ATOMIC_ACQUIRE));
}

static bool
bt_irq_quiet(vm_offset_t uart)
{
	wr(uart, GENI_S_CLEAR, rd(uart, GENI_S_IRQ));
	wr(uart, GENI_M_CLEAR, rd(uart, GENI_M_IRQ));
	return rx_left == 0 && (rd(uart, GENI_RX_STATUS) & 0x1ffffff) == 0;
}

static void
bridge_hci(void)
{
	static uint8_t rx[H4_FRAME_MAX], tx[H4_FRAME_MAX];
	static const uint8_t wake_ack = QCA_IBS_WAKE_ACK;
	static const uint8_t wake_ind = QCA_IBS_WAKE_IND, sleep_ind = QCA_IBS_SLEEP_IND;
	unsigned have = 0;
	unsigned reported = 0;
	bool host_awake = true, reported_wait = false;
	uint64_t sleep_at = 0, wake_by = 0, say_at = 0, irq_second_at = 0;
	uint32_t irq_minute = 0, irq_naps = 0, irq_long = 0, irq_missed = 0, irq_empty = 0, irq_empty_from = 0;
	unsigned ibs_wakes = 0, ibs_sleeps = 0;
	bool after_long_quiet = false, after_irq = false;
	uint64_t naps = 0, looks = 0;

	/* The IBS-gated wait is adapted from xiongnemo/hakios-alioth. Track
	 * each UART direction independently and hold TX until its wake ACK. */
	if (bt_idle_ms != 0) {
		clock_interval_to_deadline(100, NSEC_PER_MSEC, &sleep_at);
		bt_log("munch-bt: checking the UART every %u ms while the controller sleeps (bt_idle)\n", bt_idle_ms);
	}

	if (!munch_bt_host_start(bt_address)) {
		bt_log("munch-bt: iOS transport setup failed\n");
		return;
	}
	bt_log("munch-bt: iOS H4BC transport ready\n");
	bt_irq_on = bt_idle_ms != 0 && bt_irq_start(uart);
	if (bt_irq_on) {
		clock_interval_to_deadline(60, NSEC_PER_SEC, &say_at);
	}
	while (!__atomic_load_n(&bt_stopping, __ATOMIC_ACQUIRE)) {
		uint64_t deadline;
		uint8_t byte;
		unsigned rx_top = rx_bytes;

		clock_interval_to_deadline(1, NSEC_PER_MSEC, &deadline);
		while (mach_absolute_time() < deadline && uart_read_byte(mach_absolute_time(), &byte)) {
			if (have == 0) {
				if (byte == QCA_IBS_WAKE_IND) {
					bt_peer_asleep = false;
					ibs_wakes++;
					bool acked = uart_send(&wake_ack, 1);

					if (bt_idle_ms != 0 && !acked) {
						bt_log("munch-bt: IBS wake acknowledgement TX timeout\n");
						goto out;
					}
					continue;
				}
				if (bt_idle_ms != 0) {
					if (byte == QCA_IBS_SLEEP_IND) {
						bt_peer_asleep = true;
						ibs_sleeps++;
						continue;
					}
					if (byte == QCA_IBS_WAKE_ACK) {
						if (wake_by != 0) {
							host_awake = true;
							wake_by = 0;
						}
						continue;
					}
					bt_peer_asleep = false;
				}
			}
			rx[have++] = byte;
			unsigned length = munch_bt_h4_length(rx, have);
			if (length == UINT32_MAX) {
				have = 0;
			} else if (length != 0 && length == have) {
				if (rx[0] != 1) {
					deliver_hci_reply(rx, length);
				}
				have = 0;
			}
		}
		unsigned length = munch_bt_read_tx(tx, host_awake);
		if (bt_irq_on) {
			bool brought = rx_bytes != rx_top;
			uint64_t now = mach_absolute_time();

			if (after_long_quiet && brought && ++irq_missed >= BT_IRQ_MISSES) {
				bt_irq_give_up(uart, "bytes after whole waits without an interrupt", irq_missed);
			}
			if (after_irq && !brought && length == 0) {
				irq_empty++;
			}
			after_long_quiet = after_irq = false;
			if (now >= irq_second_at) {
				if (irq_second_at && irq_empty - irq_empty_from > BT_IRQ_STORM) {
					bt_irq_give_up(uart, "empty interrupts in a second", irq_empty - irq_empty_from);
				}
				irq_empty_from = irq_empty;
				clock_interval_to_deadline(1, NSEC_PER_SEC, &irq_second_at);
			}
			if (now >= say_at) {
				uint32_t irqs = __atomic_load_n(&bt_irqs, __ATOMIC_ACQUIRE);

				if (irq_minute == 0 && irqs == 0 && ibs_wakes != 0) {
					bt_irq_give_up(uart, "no interrupt in the first minute, though the controller woke", ibs_wakes);
				} else if (irq_minute < 12) {
					bt_log("munch-bt: bt_irq: minute %u, %u armed waits, %u long, %u interrupts, %u empty, %u missed\n",
					    irq_minute + 1, irq_naps, irq_long, irqs, irq_empty, irq_missed);
				}
				bt_log("munch-bt: %llu idle waits, %llu short looks, %u IBS wakes, %u IBS sleeps\n",
				    naps, looks, ibs_wakes, ibs_sleeps);
				irq_minute++;
				irq_naps = irq_long = irq_missed = 0;
				naps = looks = 0;
				clock_interval_to_deadline(60, NSEC_PER_SEC, &say_at);
			}
		}
		if (bt_idle_ms != 0 && length == 0 && host_awake && mach_absolute_time() >= sleep_at) {
			if (!uart_send(&sleep_ind, 1)) {
				bt_log("munch-bt: IBS sleep indication TX timeout\n");
				goto out;
			}
			host_awake = false;
		}
		if (bt_idle_ms != 0 && length == 0 && have == 0 && bt_peer_asleep && !host_awake && wake_by == 0) {
			bool arm = bt_irq_on && bt_irq_quiet(uart);
			uint32_t irq_seen = __atomic_load_n(&bt_irqs, __ATOMIC_ACQUIRE);
			bool long_nap = arm && irq_seen != 0;

			if (munch_bt_wait_for_tx(long_nap ? BT_IRQ_WAIT_MS : bt_idle_ms) == THREAD_WAITING) {
				if (__atomic_load_n(&bt_stopping, __ATOMIC_ACQUIRE)) {
					clear_wait(current_thread(), THREAD_AWAKENED);
					break;
				}
				if (arm) {
					gic_v3_spi_unmask(BT_IRQ_SPI);
				}
				wait_result_t waited = thread_block(THREAD_CONTINUE_NULL);

				if (arm) {
					gic_v3_spi_mask(BT_IRQ_SPI);
					after_irq = __atomic_load_n(&bt_irqs, __ATOMIC_ACQUIRE) != irq_seen;
					after_long_quiet = long_nap && !after_irq && waited == THREAD_TIMED_OUT;
					irq_naps++;
					irq_long += long_nap;
				}
				naps++;
				if (!reported_wait) {
					bt_log("munch-bt: entered IBS idle wait (bt_idle)\n");
					reported_wait = true;
				}
				continue;
			}
		}
		if (wake_by != 0 && mach_absolute_time() >= wake_by) {
			bt_log("munch-bt: IBS wake acknowledgement timeout\n");
			goto out;
		}
		if (bt_idle_ms != 0 && length != 0 && !host_awake && wake_by == 0) {
			if (!uart_send(&wake_ind, 1)) {
				bt_log("munch-bt: IBS wake indication TX timeout\n");
				goto out;
			}
			clock_interval_to_deadline(1000, NSEC_PER_MSEC, &wake_by);
		}
		if (length == 0 || !host_awake) {
			looks++;
			/* At 460800 baud a quarter millisecond is less than 12 RX bytes. */
			assert_wait_timeout((event_t)&bt_stopping, THREAD_UNINT, 250, NSEC_PER_USEC);
			thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		if (bt_idle_ms != 0) {
			clock_interval_to_deadline(100, NSEC_PER_MSEC, &sleep_at);
		}
		if (tx[0] == 4) {
			continue;
		}
		uint16_t opcode = tx[0] == 1 ? read_le16(tx + 1) : 0;
		if (tx[0] == 1 && (tx[2] >> 2) == 0x3f) {
			apple_vendor_command(tx, length);
		} else if (emulate_sco_reporting && tx[0] == 1 && length == 5 &&
		    opcode == HCI_WRITE_ERRONEOUS_REPORTING && tx[4] <= 1) {
			const uint8_t reply[] = { 4, 0x0e, 4, 1, tx[1], tx[2], 0 };
			munch_btsk_deliver(reply, sizeof(reply));
			bt_log("munch-bt: iOS SCO reporting setup acknowledged locally\n");
		} else if (opcode == HCI_LE_READ_PERIODIC_LIST_SIZE && length == 4) {
			const uint8_t reply[] = { 4, 0x0e, 5, 1, tx[1], tx[2], 0, 0 };
			munch_btsk_deliver(reply, sizeof(reply));
			bt_log("munch-bt: iOS periodic advertiser list is disabled\n");
		} else if (!uart_send(tx, length)) {
			bt_log("munch-bt: iOS H4 TX timeout (type %u, %u bytes)\n", tx[0], length);
			goto out;
		} else if (opcode == HCI_SET_EVENT_MASK && length == 12) {
			bt_log("munch-bt: iOS HCI event mask LE meta=%u\n", !!(tx[11] & 0x20));
		} else if (opcode == HCI_LE_SET_EVENT_MASK && length == 12) {
			bt_log("munch-bt: iOS LE event mask legacy advertising=%u\n", !!(tx[4] & 0x02));
		} else if (opcode == HCI_LE_SET_SCAN_PARAMETERS && length == 11) {
			bt_log("munch-bt: iOS LE scan type=%u interval=%u window=%u address type=%u filter policy=%u\n",
			    tx[4], read_le16(tx + 5), read_le16(tx + 7), tx[9], tx[10]);
		} else if (opcode == HCI_LE_SET_SCAN_ENABLE && length == 6) {
			bt_log("munch-bt: iOS LE scan enable %u\n", tx[4]);
		} else if (tx[0] == 1 && reported++ < 24) {
			bt_log("munch-bt: iOS HCI command %#x sent\n", opcode);
		}
		if (tx[0] == 1) {
			bt_conn_command(opcode, tx, length);
		} else if (tx[0] == 2 && length >= 11 && read_le16(tx + 7) == 0x0006 && bt_conn_lines++ < BT_CONN_TRACE_LINES) {
			bt_conn_smp("iOS", tx + 9);
		}
	}
out:
	if (bt_irq_on) {
		bt_irq_stop(uart);
	}
}


void
hakios_munch_bt_quiesce(void)
{
	__atomic_store_n(&bt_stopping, true, __ATOMIC_RELEASE);
	if (__atomic_exchange_n(&bt_powered, false, __ATOMIC_ACQ_REL)) {
		wr(tlmm, GPIO_IO(BT_EN), 0);
	}
}

/* Wait for the UART worker before loader return stops the other CPUs. */
void
hakios_munch_bt_stop(void)
{
	uint64_t deadline;

	__atomic_store_n(&bt_stopping, true, __ATOMIC_RELEASE);
	munch_bt_wake_tx();
	clock_interval_to_deadline(1500, NSEC_PER_MSEC, &deadline);
	while (__atomic_load_n(&bt_worker_active, __ATOMIC_ACQUIRE)) {
		if (mach_absolute_time() >= deadline) {
			bt_log("munch-bt: UART worker did not stop before loader return\n");
			return;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
}

static void
probe_controller(void)
{
	static const uint8_t version = QCA_VERSION;
	struct hci_event event;

	if (!hci_command(QCA_EDL, &version, 1, &event) ||
	    event.length != 18 || event.data[4] != QCA_VERSION) {
		return;
	}
	uint16_t product = read_le16(event.data + 6);
	uint16_t rom = read_le16(event.data + 12);
	bt_log("munch-bt: ROM response, product=%#x ROM=%#x\n", product, rom);
	if (probe_level < 2 || (probe_level == 4 && !switch_operating_baud()) || !load_firmware(product, rom)) {
		return;
	}
	if (bt_idle_ms != 0) {
		const uint8_t wake_ind = QCA_IBS_WAKE_IND;
		uint64_t deadline;

		clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
		if (!uart_send(&wake_ind, 1) || !read_event(deadline, NULL)) {
			bt_log("munch-bt: initial IBS wake acknowledgement timeout\n");
			return;
		}
	}
	static const uint16_t queries[] = { 0x0c03, 0x1001, 0x1003, 0x1005, 0x2002 };
	for (unsigned i = 0; i < sizeof(queries) / sizeof(queries[0]); i++) {
		if (!hci_command(queries[i], NULL, 0, &event)) {
			return;
		}
		bt_log("munch-bt: HCI command %#x passed\n", queries[i]);
	}
	if (probe_level >= 3) {
		if (bt_rx_flow == 1) {
			unsigned depth = (rd(uart, GENI_HW_PARAM_1) >> 16) & 0x3f;

			if (depth < 4) {
				bt_log("munch-bt: SE6 reported an invalid RX FIFO depth\n");
				return;
			}
			/* Give the RX FIFO room to absorb bytes in flight. Restart the
			 * receiver without forcing RFR open, as in
			 * dekefake/hackios-op8pro 09d8c0aa89bdb1d8a166d7f54c9fb33b1de04da3. */
			wr(uart, GENI_S_CTRL, GENI_ABORT);
			if (!wait_reg(uart, GENI_STATUS, GENI_ACTIVE, 0, 10)) {
				bt_log("munch-bt: SE6 did not stop before enabling RX flow control\n");
				return;
			}
			rx_left = 0;
			for (unsigned i = 0; i < depth && (rd(uart, GENI_RX_STATUS) & 0x1ffffff) != 0; i++) {
				(void)rd(uart, GENI_RX_FIFO);
			}
			wr(uart, GENI_RX_RFR_WATERMARK, depth - 2);
			wr(uart, GENI_S_CLEAR, UINT32_MAX);
			wr(uart, GENI_S_CMD, 1u << 27);
			bt_log("munch-bt: RX flow control enabled (FIFO depth %u)\n", depth);
		}
		bridge_hci();
		return;
	}
	const uint8_t event_mask[8] = { [7] = 0x20 }; /* LE Meta Event */
	const uint8_t le_event_mask[8] = { 0x02 };     /* LE Advertising Report */
	const uint8_t scan_parameters[] = { 0, 0x30, 0, 0x30, 0, 0, 0 };
	const uint8_t enable_scan[] = { 1, 1 }, disable_scan[] = { 0, 0 };
	if (!hci_command(0x0c01, event_mask, sizeof(event_mask), &event) ||
	    !hci_command(0x2001, le_event_mask, sizeof(le_event_mask), &event) ||
	    !hci_command(0x200b, scan_parameters, sizeof(scan_parameters), &event)) {
		return;
	}
	const unsigned scan_ms[] = { 150, 5000 };
	for (unsigned pass = 0; pass < sizeof(scan_ms) / sizeof(scan_ms[0]); pass++) {
		uint64_t deadline;
		unsigned events = 0, reports = 0, start_bytes;

		if (!hci_command(0x200c, enable_scan, sizeof(enable_scan), &event)) {
			return;
		}
		wr(uart, GENI_S_CLEAR, UINT32_MAX);
		start_bytes = rx_bytes;
		rx_wake = rx_sleep = rx_wake_ack = 0;
		bt_log("munch-bt: scan enabled, status=%#x IOS=%#x\n", rd(uart, GENI_STATUS), rd(uart, GENI_IOS));
		clock_interval_to_deadline(scan_ms[pass], NSEC_PER_MSEC, &deadline);
		while (read_event(deadline, &event)) {
			events++;
			if (event.code == 0x3e && event.length >= 2 && event.data[0] == 2) {
				reports += event.data[1];
			}
		}
		bt_log("munch-bt: scan %u ms: %u reports, %u events, %u RX bytes, status=%#x IOS=%#x IRQ=%#x\n",
		    scan_ms[pass], reports, events, rx_bytes - start_bytes,
		    rd(uart, GENI_STATUS), rd(uart, GENI_IOS), rd(uart, GENI_S_IRQ));
		if (!hci_command(0x200c, disable_scan, sizeof(disable_scan), &event)) {
			bt_log("munch-bt: scan stop failed, status=%#x, RX wake/sleep/ack=%u/%u/%u\n",
			    rd(uart, GENI_STATUS), rx_wake, rx_sleep, rx_wake_ack);
			return;
		}
		bt_log("munch-bt: scan disabled after %u ms, RX wake/sleep/ack=%u/%u/%u\n",
		    scan_ms[pass], rx_wake, rx_sleep, rx_wake_ack);
	}
}

static void
probe(void)
{
	uint32_t saved_cfg[sizeof(bt_pins) / sizeof(bt_pins[0])];
	uint32_t saved_io[sizeof(bt_pins) / sizeof(bt_pins[0])];

	if (__atomic_load_n(&bt_stopping, __ATOMIC_ACQUIRE)) {
		return;
	}
	bt_log("munch-bt: probe %u entered\n", probe_level);
	gcc = ml_io_map(GCC_PHYS, 0x60000);
	tlmm = ml_io_map(TLMM_PHYS, 0x80000);
	if (gcc == 0 || tlmm == 0) {
		bt_log("munch-bt: cannot map GCC or TLMM\n");
		return;
	}
	if (!(rd(tlmm, GPIO_CFG(WLAN_EN)) & GPIO_OUTPUT) || !(rd(tlmm, GPIO_IO(WLAN_EN)) & 1)) {
		bt_log("munch-bt: shared radio power is off; start Wi-Fi for this probe\n");
		return;
	}
	if (!clock_start()) {
		bt_log("munch-bt: SE6 clock unavailable\n");
		goto done;
	}
	bt_log("munch-bt: SE6 clock running, checking the UART protocol\n");
	uart = ml_io_map(UART_PHYS, 0x4000);
	if (uart == 0 || ((rd(uart, GENI_PROTOCOL) >> 8) & 0xff) != 2 ||
	    (rd(uart, GENI_IF_DISABLE) & 1) || (rd(uart, GENI_STATUS) & GENI_ACTIVE)) {
		bt_log("munch-bt: SE6 is not an idle FIFO UART\n");
		goto done;
	}
	for (unsigned i = 0; i < sizeof(bt_pins) / sizeof(bt_pins[0]); i++) {
		saved_cfg[i] = rd(tlmm, GPIO_CFG(bt_pins[i]));
		saved_io[i] = rd(tlmm, GPIO_IO(bt_pins[i]));
	}
	bt_log("munch-bt: configuring the Bluetooth pins and resetting the controller\n");
	wr(tlmm, GPIO_IO(BT_EN), 0);
	wr(tlmm, GPIO_CFG(BT_EN), GPIO_OUTPUT);
	delay_for_interval(50, NSEC_PER_MSEC);
	for (unsigned pin = 16; pin <= 19; pin++) {
		wr(tlmm, GPIO_CFG(pin), GPIO_QUP6);
	}
	wr(tlmm, GPIO_CFG(SW_CTRL), 0);
	uint32_t saved_rfr = bt_rx_flow == 1 ? rd(uart, GENI_RX_RFR_WATERMARK) : 0;
	bt_log("munch-bt: configuring the UART FIFOs\n");
	uart_setup();
	wr(tlmm, GPIO_IO(BT_EN), 2);
	__atomic_store_n(&bt_powered, true, __ATOMIC_RELEASE);
	delay_for_interval(100, NSEC_PER_MSEC);
	bt_log("munch-bt: SE6 at 115200, SW_CTRL=%u, DFS=%u, divider=%u\n",
	    rd(tlmm, GPIO_IO(SW_CTRL)) & 1, clock_level, clock_divider);
	probe_controller();
	hakios_munch_bt_quiesce();
	wr(uart, GENI_S_CTRL, GENI_ABORT);
	if (rd(uart, GENI_STATUS) & 1) {
		wr(uart, GENI_M_CTRL, GENI_ABORT);
	}
	if (wait_reg(uart, GENI_STATUS, GENI_ACTIVE, 0, 10) && bt_rx_flow == 1) {
		wr(uart, GENI_RX_RFR_WATERMARK, saved_rfr);
	}
	wr(uart, GENI_M_CLOCK, 0);
	wr(uart, GENI_S_CLOCK, 0);
	for (unsigned i = 0; i < sizeof(bt_pins) / sizeof(bt_pins[0]); i++) {
		wr(tlmm, GPIO_IO(bt_pins[i]), saved_io[i] & 2);
		wr(tlmm, GPIO_CFG(bt_pins[i]), saved_cfg[i]);
	}
done:
	clock_stop();
	bt_log("munch-bt: UART cleanup complete, AP vote=%u\n", !!(rd(gcc, GCC_AP_VOTE) & SE6_VOTE));
}

static void
probe_thread(__unused void *arg, __unused wait_result_t result)
{
	probe();
	__atomic_store_n(&bt_worker_active, false, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

void
hakios_munch_bt_radio_ready(void)
{
	static bool started;
	unsigned level;
	thread_t thread;

	if (!PE_parse_boot_argn("munch_bt", &level, sizeof(level)) || level == 0 || level > 4 ||
	    __atomic_exchange_n(&started, true, __ATOMIC_ACQ_REL)) {
		return;
	}
	probe_level = level;
	if (level >= 3) {
		/* munch_bt_rfr=1  Enables UART RX flow control for the iOS bridge. */
		(void)PE_parse_boot_argn("munch_bt_rfr", &bt_rx_flow, sizeof(bt_rx_flow));
		hakios_idle_arg("bt_idle", &bt_idle_ms, HAKIOS_IDLE_BT);
		bt_idle_ms = MIN(bt_idle_ms, 100u);
	}
	__atomic_store_n(&bt_worker_active, true, __ATOMIC_RELEASE);
	if (kernel_thread_start(probe_thread, NULL, &thread) != KERN_SUCCESS) {
		__atomic_store_n(&bt_worker_active, false, __ATOMIC_RELEASE);
		__atomic_store_n(&started, false, __ATOMIC_RELEASE);
		bt_log("munch-bt: could not start the Bluetooth worker\n");
		return;
	}
	thread_deallocate(thread);
}
