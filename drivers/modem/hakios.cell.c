/*
 * en1: the modem's packets as a network interface Darwin will use.
 *
 * Darwin's own cellular interface (pdp_ip0) is made by its baseband stack, which is not here. What
 * is here is the kernel's Ethernet-looking interface (hakios.net.c) and configd, which treats an
 * Ethernet interface whose link comes up the way it treats a USB Ethernet adapter: it runs DHCP
 * on it, takes the address, the router and the DNS servers it is given, and routes through it.
 * So the modem's IP packets (hakios.ipa.c, QMAP mux 1) are shown as Ethernet frames between two
 * made-up stations, the interface's and "the router's", and this file answers, in the kernel,
 * what the stack asks of the router: ARP for any address (everything is behind the router) and
 * DHCP with the data session's settings (the address and DNS servers the modem got from the
 * network, hakios.mpss.c, QMI WDS). Packets to the router go to the modem; packets from the modem
 * come from the router. The optional X55 IPv6 session uses router discovery.
 *
 * The mask and the router given to DHCP are not the modem's: a cellular session is a point-to-point
 * link, and its "gateway" need not be in any subnet with the address, which DHCP cannot express.
 * The interface gets a /24 around its address with the router at its .1 (or .2): any router will
 * do, since every packet goes to the modem anyway.
 * cell_ipv4_guard=1: route only IPv4 unicast, validate local DHCP, and refresh changed leases
 * (upstream 41e9deb0 and 95e2d6d2).
 */
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/kpi_mbuf.h>
#include <sys/systm.h>
#include <sys/hakios.net.h>
#include <sys/hakios.ipa.h>

#define CELL_UNIT               1
#define CELL_MUX6               2
#define CELL_MUX                1               /* the QMAP mux id the session is bound to (WDS Bind Mux Data Port) */

static const uint8_t cell_mac[6] = { 0x02, 0x68, 0x61, 0x6b, 0x69, 0x01 };      /* locally administered: "haki", 1 */
static const uint8_t router_mac[6] = { 0x02, 0x68, 0x61, 0x6b, 0x69, 0xfe };

static LCK_GRP_DECLARE(cell_lock_group, "hakios-cell");
static LCK_MTX_DECLARE(cell_lock, &cell_lock_group);
static struct {
	bool            up;
	uint32_t        address, mask, router, dns1, dns2, mtu;        /* host order; what DHCP gives out */
	uint32_t        modem_mask, modem_gateway;                      /* what the modem said, for the log */
} session;
static struct {
	bool up;
	uint8_t prefix[8], dns[2][16];
	uint32_t mtu;
} session6;
static struct {
	uint64_t        arp, dhcp, to_modem, from_modem, dropped_out, dropped_in, not_ip4;
} cell_count;
static bool cell_attached, cell_trace, cell_ipv4_guard;
static bool (*cell_send)(uint8_t mux, const void *packet, size_t length);

static inline uint16_t
get16(const uint8_t *p)
{
	return (uint16_t)(p[0] << 8 | p[1]);
}

static inline uint32_t
get32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static inline void
put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static inline void
put16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}

static uint16_t
checksum(const uint8_t *data, size_t length)
{
	uint32_t sum = 0;

	for (size_t i = 0; i + 1 < length; i += 2) {
		sum += (uint32_t)data[i] << 8 | data[i + 1];
	}
	if (length & 1) {
		sum += (uint32_t)data[length - 1] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

/* Find a synthetic subnet whose network and broadcast addresses both differ from the lease. */
static uint32_t
cell_mask(uint32_t address)
{
	for (unsigned bits = 24; bits >= 8; bits--) {
		uint32_t mask = UINT32_MAX << (32 - bits);
		uint32_t host = address & ~mask;

		if (host != 0 && host != ~mask) {
			return mask;
		}
	}
	return 0;
}

/* ---- ARP: the router answers for everything ---------------------------------------------------- */

static bool
arp_answer(const uint8_t *frame, size_t length)
{
	const uint8_t *arp = frame + 14;
	uint8_t reply[42];

	/* Ethernet/IPv4, a request, not for our own address */
	if (length < 42 || get32(arp) != 0x00010800 || arp[4] != 6 || arp[5] != 4 || arp[7] != 1 || get32(arp + 24) == session.address) {
		return false;
	}
	if (cell_ipv4_guard && (!session.up || (get32(arp + 14) != 0 && get32(arp + 14) != session.address))) {
		return false;
	}
	memcpy(reply, frame + 6, 6);                    /* to the asker */
	memcpy(reply + 6, router_mac, 6);
	put16(reply + 12, 0x0806);
	put32(reply + 14, 0x00010800);
	reply[18] = 6; reply[19] = 4;
	put16(reply + 20, 2);                           /* a reply */
	memcpy(reply + 22, router_mac, 6);              /* "that address is me" */
	memcpy(reply + 28, arp + 24, 4);
	memcpy(reply + 32, arp + 8, 10);                /* the asker's addresses */
	cell_count.arp++;
	if (cell_trace) {
		printf("cell: ARP: %u.%u.%u.%u is the router\n", arp[24], arp[25], arp[26], arp[27]);
	}
	hakios_net_input_unit(CELL_UNIT, reply, sizeof(reply));
	return true;
}

/* ---- DHCP: the session's settings ---------------------------------------------------------------- */

#define DHCP_DISCOVER           1
#define DHCP_OFFER              2
#define DHCP_REQUEST            3
#define DHCP_ACK                5
#define DHCP_NAK                6

/* Locate a local DHCP request and bound its options by the datagram when guarding IPv4. */
static bool
dhcp_request(const uint8_t *frame, size_t length, const uint8_t **udp, const uint8_t **end)
{
	const uint8_t *ip = frame + 14;
	size_t ihl;

	if (length < 14 + 20 + 8 + 240 || (ip[0] >> 4) != 4 || ip[9] != 17) {
		return false;
	}
	ihl = 4 * (ip[0] & 0xf);
	if (ihl < 20 || 14 + ihl + 8 + 240 > length) {
		return false;
	}
	*udp = ip + ihl;
	if (get16(*udp + 2) != 67) {
		return false;
	}
	*end = frame + length;
	if (cell_ipv4_guard) {
		uint32_t to = get32(ip + 16);
		size_t ip_length = get16(ip + 2), udp_length = get16(*udp + 4);

		if ((get16(ip + 6) & 0x3fff) != 0 || get16(*udp) != 68 || (to != UINT32_MAX && to != session.router) ||
		    ip_length > length - 14 || udp_length < 8 + 240 || ip_length != ihl + udp_length) {
			return false;
		}
		*end = ip + ip_length;
	}
	return true;
}

/* The answer to a DHCP request: an offer for a discover, an acknowledgement for a request, with the session's settings. */
static bool
dhcp_answer(const uint8_t *udp, const uint8_t *end)
{
	const uint8_t *request = udp + 8, *option;
	uint8_t reply[14 + 20 + 8 + 240 + 64], *ip = reply + 14, *rudp = ip + 20, *bootp = rudp + 8, *o;
	uint32_t type = 0, wanted = 0, kind;
	size_t size;
	bool stale_lease;

	if (request[0] != 1 || request[1] != 1 || request[2] != 6 || get32(request + 236) != 0x63825363) {
		return false;
	}
	/* the options: the message type, the address asked for */
	for (option = request + 240; option < end && *option != 255; option += option[0] == 0 ? 1 : 2 + option[1]) {
		if (option[0] == 0) {
			continue;
		}
		if (end - option < 2 || option[1] > end - option - 2) {
			if (cell_ipv4_guard) {
				return false;
			}
			break;
		}
		if (option[0] == 53 && option[1] == 1) {
			type = option[2];
		} else if (option[0] == 50 && option[1] == 4) {
			wanted = get32(option + 2);
		}
	}
	if (cell_ipv4_guard && option == end) {
		return false;
	}
	if (type != DHCP_DISCOVER && type != DHCP_REQUEST) {
		return false;
	}
	stale_lease = (wanted != 0 && wanted != session.address) ||
	    (cell_ipv4_guard && get32(request + 12) != 0 && get32(request + 12) != session.address);
	kind = type == DHCP_DISCOVER ? DHCP_OFFER : stale_lease ? DHCP_NAK : DHCP_ACK;
	bzero(reply, sizeof(reply));
	/* BOOTP */
	bootp[0] = 2; bootp[1] = 1; bootp[2] = 6;      /* a reply, Ethernet */
	memcpy(bootp + 4, request + 4, 4);              /* the transaction */
	memcpy(bootp + 10, request + 10, 2);            /* the flags (broadcast) */
	if (kind != DHCP_NAK) {
		put32(bootp + 16, session.address);     /* yiaddr */
		put32(bootp + 20, session.router);      /* siaddr */
	}
	memcpy(bootp + 28, request + 28, 16);           /* the client's hardware address */
	put32(bootp + 236, 0x63825363);
	o = bootp + 240;
	*o++ = 53; *o++ = 1; *o++ = (uint8_t)kind;
	*o++ = 54; *o++ = 4; put32(o, session.router); o += 4;      /* the server: the router */
	if (kind != DHCP_NAK) {
		*o++ = 51; *o++ = 4; put32(o, 86400); o += 4;           /* a day's lease */
		*o++ = 1; *o++ = 4; put32(o, session.mask); o += 4;
		*o++ = 3; *o++ = 4; put32(o, session.router); o += 4;
		if (session.dns1 != 0 || session.dns2 != 0) {
			*o++ = 6; *o++ = (uint8_t)(4 * ((session.dns1 != 0) + (session.dns2 != 0)));
			if (session.dns1 != 0) { put32(o, session.dns1); o += 4; }
			if (session.dns2 != 0) { put32(o, session.dns2); o += 4; }
		}
		if (session.mtu >= 576 && session.mtu <= 1500) {
			*o++ = 26; *o++ = 2; put16(o, session.mtu); o += 2;
		}
	}
	*o++ = 255;
	size = (size_t)(o - bootp);
	if (size < 300) {
		size = 300;                             /* the traditional minimum, padded with zeros */
	}
	/* UDP 67 -> 68, no checksum */
	put16(rudp, 67); put16(rudp + 2, 68); put16(rudp + 4, (uint32_t)(8 + size)); put16(rudp + 6, 0);
	/* IPv4 from the router to everyone */
	ip[0] = 0x45; ip[1] = 0;
	put16(ip + 2, (uint32_t)(20 + 8 + size));
	put16(ip + 4, 0); put16(ip + 6, 0);
	ip[8] = 64; ip[9] = 17;
	put32(ip + 12, session.router);
	put32(ip + 16, 0xffffffff);
	put16(ip + 10, checksum(ip, 20));
	/* Ethernet to the client */
	memcpy(reply, request + 28, 6);
	memcpy(reply + 6, router_mac, 6);
	put16(reply + 12, 0x0800);
	cell_count.dhcp++;
	printf("cell: DHCP %s answered with %s: %u.%u.%u.%u/%u.%u.%u.%u, router %u.%u.%u.%u, DNS %u.%u.%u.%u %u.%u.%u.%u, MTU %u\n",
	    type == DHCP_DISCOVER ? "discover" : "request", kind == DHCP_OFFER ? "an offer" : kind == DHCP_ACK ? "an acknowledgement" : "a refusal",
	    session.address >> 24, (session.address >> 16) & 0xff, (session.address >> 8) & 0xff, session.address & 0xff,
	    session.mask >> 24, (session.mask >> 16) & 0xff, (session.mask >> 8) & 0xff, session.mask & 0xff,
	    session.router >> 24, (session.router >> 16) & 0xff, (session.router >> 8) & 0xff, session.router & 0xff,
	    session.dns1 >> 24, (session.dns1 >> 16) & 0xff, (session.dns1 >> 8) & 0xff, session.dns1 & 0xff,
	    session.dns2 >> 24, (session.dns2 >> 16) & 0xff, (session.dns2 >> 8) & 0xff, session.dns2 & 0xff, session.mtu);
	hakios_net_input_unit(CELL_UNIT, reply, 14 + 20 + 8 + size);
	return true;
}

/* dekefake/hackios-op8pro befec8d (APSL 2.0): present a point-to-point PDN as
 * Ethernet with a local router, a SLAAC prefix and DNS from WDS.
 */
static const uint8_t router6[16] = { 0xfe, 0x80, [15] = 1 };
static const uint8_t nodes6[16] = { 0xff, 2, [15] = 1 };

static bool
linklocal6(const uint8_t *address)
{
	return address[0] == 0xfe && (address[1] & 0xc0) == 0x80;
}

/* IPv6 neighbor discovery uses the IPv6 pseudo-header for its checksum. */
static uint16_t
icmp6_checksum(const uint8_t *ip, const uint8_t *icmp, size_t length)
{
	uint32_t sum = 58u + (uint32_t)length;

	for (size_t i = 8; i < 40; i += 2) {
		sum += (uint32_t)ip[i] << 8 | ip[i + 1];
	}
	for (size_t i = 0; i + 1 < length; i += 2) {
		sum += (uint32_t)icmp[i] << 8 | icmp[i + 1];
	}
	if (length & 1) {
		sum += (uint32_t)icmp[length - 1] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

static void
cell_ipv6_destination(uint8_t *frame, const uint8_t *address)
{
	if (address[0] == 0xff) {
		frame[0] = frame[1] = 0x33;
		memcpy(frame + 2, address + 12, 4);
	} else {
		memcpy(frame, cell_mac, sizeof(cell_mac));
	}
}

static void
cell_icmp6(const uint8_t *source, const uint8_t *dest, const uint8_t *icmp, size_t length)
{
	uint8_t frame[14 + 40 + 104] = {0};
	uint8_t *ip = frame + 14;

	cell_ipv6_destination(frame, dest);
	memcpy(frame + 6, router_mac, 6);
	put16(frame + 12, 0x86dd);
	ip[0] = 0x60;
	put16(ip + 4, (uint32_t)length);
	ip[6] = 58;
	ip[7] = 255;
	memcpy(ip + 8, source, 16);
	memcpy(ip + 24, dest, 16);
	memcpy(ip + 40, icmp, length);
	put16(ip + 42, icmp6_checksum(ip, icmp, length));
	hakios_net_input_unit(CELL_UNIT, frame, 54 + length);
}

/* All addresses in the advertised prefix are routed through the PDN. */
static void
cell_send_ra(const uint8_t *dest)
{
	static const uint8_t zero[16];
	uint8_t ra[104] = { [0] = 134, [4] = 64, [16] = 1, [17] = 1, [24] = 5, [25] = 1,
	    [32] = 3, [33] = 4, [34] = 64, [35] = 0x40 };
	size_t length = 64;

	put16(ra + 6, 60);
	memcpy(ra + 18, router_mac, 6);
	put32(ra + 28, session6.mtu);
	put32(ra + 36, 3600);
	put32(ra + 40, 60);
	memcpy(ra + 48, session6.prefix, sizeof(session6.prefix));
	for (unsigned i = 0; i < 2; i++) {
		if (memcmp(session6.dns[i], zero, sizeof(zero)) != 0) {
			if (length == 64) {
				ra[64] = 25;
				put32(ra + 68, 60);
				length += 8;
			}
			memcpy(ra + length, session6.dns[i], 16);
			length += 16;
			ra[65] = (uint8_t)((length - 64) / 8);
		}
	}
	cell_icmp6(router6, dest, ra, length);
}

static bool
cell_transmit6(const uint8_t *ip, size_t length)
{
	static const uint8_t zero[16];
	if (length < 40 || (ip[0] >> 4) != 6) {
		return false;
	}
	const uint8_t *source = ip + 8, *dest = ip + 24, *icmp = ip + 40;
	size_t payload = (size_t)(ip[4] << 8 | ip[5]);
	if (payload > length - 40) {
		return false;
	}
	if (ip[6] == 58 && payload >= 8) {
		if (icmp[0] == 133 || icmp[0] == 135) {
			if (ip[7] != 255 || icmp[1] != 0 || icmp6_checksum(ip, icmp, payload) != 0) {
				return false;
			}
			if (icmp[0] == 133) {
				if (linklocal6(source)) {
					cell_send_ra(source);
				} else if (memcmp(source, zero, sizeof(zero)) == 0) {
					cell_send_ra(nodes6);
				}
			} else if (payload >= 24 && memcmp(icmp + 8, router6, sizeof(router6)) == 0 &&
			    memcmp(source, zero, sizeof(zero)) != 0) {
				uint8_t na[32] = { [0] = 136, [4] = 0xe0, [24] = 2, [25] = 1 };

				memcpy(na + 8, icmp + 8, 16);
				memcpy(na + 26, router_mac, 6);
				cell_icmp6(icmp + 8, source, na, sizeof(na));
			}
			return true;
		}
		if (icmp[0] >= 134 && icmp[0] <= 137) {
			return true;
		}
	}
	if (dest[0] == 0xff || linklocal6(dest) || linklocal6(source)) {
		return true;
	}
	return cell_send(CELL_MUX6, ip, 40 + payload);
}

void
hakios_cell_announce6(void)
{
	lck_mtx_lock(&cell_lock);
	if (session6.up) {
		cell_send_ra(nodes6);
	}
	lck_mtx_unlock(&cell_lock);
}

void
hakios_cell_session6(const uint8_t *address, const uint8_t *dns1, const uint8_t *dns2, uint32_t mtu)
{
	lck_mtx_lock(&cell_lock);
	memset(&session6, 0, sizeof(session6));
	if (address != NULL) {
		memcpy(session6.prefix, address, sizeof(session6.prefix));
		if (dns1 != NULL) {
			memcpy(session6.dns[0], dns1, 16);
		}
		if (dns2 != NULL) {
			memcpy(session6.dns[1], dns2, 16);
		}
		session6.mtu = mtu;
		session6.up = true;
	}
	lck_mtx_unlock(&cell_lock);
	hakios_net_link_state_unit(CELL_UNIT, address != NULL);
}

/* ---- the link ----------------------------------------------------------------------------------- */

static bool
cell_routed(const uint8_t *frame, size_t length)
{
	uint32_t to;

	if (length < 14 + 20 || memcmp(frame, router_mac, 6) != 0) {
		return false;
	}
	to = get32(frame + 14 + 16);
	return (to >> 28) != 0xe && to != UINT32_MAX && to != (session.address | ~session.mask);
}

/* A frame from the stack: answered here, or its IP packet to the modem. */
static bool
cell_transmit(mbuf_t packet, size_t length)
{
	uint8_t frame[HAKIOS_NET_FRAME_MAX];
	const uint8_t *udp, *end;
	uint32_t type;
	bool ok;

	if (length < 14 || length > sizeof(frame) || mbuf_copydata(packet, 0, length, frame) != 0) {
		return false;
	}
	type = (uint32_t)frame[12] << 8 | frame[13];
	lck_mtx_lock(&cell_lock);
	if (type == 0x0806) {
		ok = !session6.up && arp_answer(frame, length);
	} else if (type == 0x0800 && dhcp_request(frame, length, &udp, &end)) {
		ok = session.up && dhcp_answer(udp, end);
		if (cell_ipv4_guard && !ok) {
			cell_count.dropped_out++;
		}
	} else if (type == 0x0800) {
		ok = session.up && (!cell_ipv4_guard || cell_routed(frame, length)) && cell_send(CELL_MUX, frame + 14, length - 14);
		if (ok) {
			cell_count.to_modem++;
		} else {
			cell_count.dropped_out++;
		}
	} else if (type == 0x86dd && session6.up) {
		ok = cell_transmit6(frame + 14, length - 14);
	} else {
		cell_count.not_ip4++;
		ok = false;
	}
	lck_mtx_unlock(&cell_lock);
	return ok;
}

/* A packet from the modem: an Ethernet frame from the router made around it. */
void
hakios_cell_receive(uint8_t mux, const uint8_t *packet, size_t length)
{
	uint8_t frame[HAKIOS_NET_FRAME_MAX];
	uint32_t version = length > 0 ? packet[0] >> 4 : 0;

	if (length < 20 || length > sizeof(frame) - 14 || (version != 4 && version != 6) ||
	    (version == 6 && mux == CELL_MUX6 && length < 40)) {
		cell_count.dropped_in++;
		return;
	}
	if (cell_trace) {
		printf("cell: %zu bytes from the modem on mux %u (IPv%u)\n", length, mux, version);
	}
	if (version == 6 && mux == CELL_MUX6) {
		/* The local Ethernet router owns neighbor discovery on this link. */
		if (packet[6] == 58 && length > 40 && packet[40] >= 133 && packet[40] <= 137) {
			return;
		}
		cell_ipv6_destination(frame, packet + 24);
	} else {
		memcpy(frame, cell_mac, 6);
	}
	memcpy(frame + 6, router_mac, 6);
	put16(frame + 12, version == 4 ? 0x0800 : 0x86dd);
	memcpy(frame + 14, packet, length);
	cell_count.from_modem++;
	hakios_net_input_unit(CELL_UNIT, frame, 14 + length);
}

#ifdef HAKIOS_MODEM
static unsigned
cell_poll(void)
{
	static unsigned ticks;
	unsigned got = hakios_ipa_poll(hakios_cell_receive);

	if (++ticks % 30000 == 0 && (cell_count.to_modem != 0 || cell_count.from_modem != 0 || cell_count.dropped_out != 0)) {
		char line[256];

		hakios_ipa_status(line, sizeof(line));
		printf("cell: so far %llu packets to the modem, %llu from it; dropped %llu out, %llu in; %llu not IPv4; ARP %llu, DHCP %llu; "
		    "IPA: %s\n", cell_count.to_modem, cell_count.from_modem, cell_count.dropped_out, cell_count.dropped_in, cell_count.not_ip4,
		    cell_count.arp, cell_count.dhcp, line);
	}
	return got;
}

#endif

static struct hakios_net_link cell_link = {
	.name = "the modem through the IPA",
	.unit = CELL_UNIT,
	.address = { 0x02, 0x68, 0x61, 0x6b, 0x69, 0x01 },
	.wireless = false,
	.up = false,
	.transmit = cell_transmit,
};

void
hakios_cell_session(bool up, uint32_t address, uint32_t mask, uint32_t gateway, uint32_t dns1, uint32_t dns2, uint32_t mtu)
{
	uint32_t router;
	bool changed;

	lck_mtx_lock(&cell_lock);
	changed = cell_ipv4_guard && session.up &&
	    (session.address != address || session.dns1 != dns1 || session.dns2 != dns2 || session.mtu != mtu);
	session.modem_mask = mask;
	session.modem_gateway = gateway;
	mask = cell_ipv4_guard ? cell_mask(address) : 0xffffff00u;
	router = (address & mask) | 1;
	if (router == address) {
		router = (address & mask) | 2;
	}
	session.address = address;
	session.mask = mask;
	session.router = router;
	session.dns1 = dns1;
	session.dns2 = dns2;
	session.mtu = mtu;
	session.up = up && address != 0 && mask != 0;
	up = session.up;
	lck_mtx_unlock(&cell_lock);
	printf("cell: the data session is %s: %u.%u.%u.%u (the modem's mask %u.%u.%u.%u and gateway %u.%u.%u.%u; en1 is told /%u and router "
	    "%u.%u.%u.%u), DNS %u.%u.%u.%u %u.%u.%u.%u, MTU %u%s\n", up ? "UP" : "down",
	    address >> 24, (address >> 16) & 0xff, (address >> 8) & 0xff, address & 0xff,
	    session.modem_mask >> 24, (session.modem_mask >> 16) & 0xff, (session.modem_mask >> 8) & 0xff, session.modem_mask & 0xff,
	    gateway >> 24, (gateway >> 16) & 0xff, (gateway >> 8) & 0xff, gateway & 0xff, (unsigned)__builtin_popcount(mask),
	    router >> 24, (router >> 16) & 0xff, (router >> 8) & 0xff, router & 0xff,
	    dns1 >> 24, (dns1 >> 16) & 0xff, (dns1 >> 8) & 0xff, dns1 & 0xff, dns2 >> 24, (dns2 >> 16) & 0xff, (dns2 >> 8) & 0xff, dns2 & 0xff,
	    mtu, cell_attached ? "" : " (no en1: the modem transport is not up)");
	if (cell_attached) {
		if (changed && up) {
			hakios_net_link_state_unit(CELL_UNIT, false);
		}
		hakios_net_link_state_unit(CELL_UNIT, up);
	}
}

bool
hakios_cell_attach_transport(const char *name, bool (*transmit)(uint8_t, const void *, size_t))
{
	if (!cell_attached) {
		uint32_t guard = 0;

		PE_parse_boot_argn("cell_ipv4_guard", &guard, sizeof(guard));
		cell_ipv4_guard = guard != 0;
		cell_link.name = name;
		cell_send = transmit;
		cell_attached = hakios_net_attach(&cell_link);
		if (cell_attached && session.up) {
			hakios_net_link_state_unit(CELL_UNIT, true);
		}
	}
	return cell_attached && cell_send == transmit;
}

#ifdef HAKIOS_MODEM
void
hakios_cell_attach(void)
{
	uint32_t t = 0;

	if (cell_attached || !hakios_ipa_data_ready()) {
		return;
	}
	PE_parse_boot_argn("modem_ipa_data_trace", &t, sizeof(t));
	cell_trace = t != 0;
	cell_link.poll = cell_poll;
	(void)hakios_cell_attach_transport("the modem through the IPA", hakios_ipa_transmit);
}
#endif
