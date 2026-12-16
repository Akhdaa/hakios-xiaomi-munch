/*
 * Ported from xiongnemo/hakios-alioth for POCO F4 (munch).
 * Clear-plist diagnostics and Trust retry from xiongnemo/hakios-alioth 0cf0d44, 51da0a1, 51381d3.
 * AMDS wire and readiness handling adapted from printlndarling/hakios-thyme 464ea40.
 * usb_trust_retry=N  1 enables timestamps, redacted clear plists and bounded Pair retry on RAM boots (default 0).
 * usbmux: the phone's side of Apple's usbmux, over the kernel's iPhone-shaped USB port (usb=3 or usb_gadget=3,
 * /dev/hakios-usb: bsd/dev/hakios.usb.c, the descriptors in hakios.dwc3.c). The computer's usbmuxd --
 * Apple Mobile Device Service on Windows, usbmuxd on Linux and macOS -- finds an iPhone there and opens
 * TCP-like connections through it to the phone's ports: lockdownd's 62078 first, the services lockdownd
 * starts after. Each one becomes a connection to 127.0.0.1 here.
 *
 * The protocol, as usbmuxd's src/device.c speaks it from the other end:
 *   a packet = a header (protocol, length -- big-endian 32-bit -- and from version 2 on: magic 0xfeedface,
 *   tx_seq, rx_seq, 16-bit) and its payload; one packet is one USB transfer each way (the kernel's write()
 *   is one transfer; what the computer sends comes as a stream here and is cut by the lengths)
 *   - protocol 0, version: the computer's {2, 0} with an 8-byte header; answered {2, 0} the same way
 *   - protocol 2, setup: one byte (7), after which both sides use the 16-byte header
 *   - protocol 6, TCP: a struct tcphdr and data. SYN opens (answered SYN|ACK, or RST when nothing listens
 *     on that port), packets with exactly ACK carry data and acknowledgements (th_ack: the next byte
 *     expected; th_win: the room left, in 256-byte units), RST closes, from either side. There is no FIN,
 *     and anything but ACK on an open connection is a reset to the computer.
 *   - protocol 1, control: messages for the computer's log; none are sent from here
 *
 * The build stages a local random UDID for the USB serial. The lockdownd launch wrapper
 * uses the same value for its UniqueDeviceID answer.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <notify.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "gnss_bootargs.h"
#include "usb_identity.h"
#include "usb_plist.h"

struct hakios_usb_iphone {
	char serial[48];
};
#define HAKIOS_USB_IPHONE       _IOW('u', 2, struct hakios_usb_iphone)
/* the computer's usbmux has come (1) or gone (0): for lockdownd, through the kernel's AppleUSBDeviceMux */
#define HAKIOS_USB_HOST         _IOW('u', 3, int)
/* the port's session: one more at every bus reset -- the cable out and in again -- and restart of the controller */
#define HAKIOS_USB_GENERATION   _IOR('u', 4, uint32_t)
/* a line of ours into the kernel's own history of the port, which comes back with the run's log whole -- the
   console's lines of a long run lose their middle, and with it a cable pulled minutes in (2026-11-02) */
struct hakios_usb_note {
	char text[160];
};
#define HAKIOS_USB_NOTE         _IOW('u', 5, struct hakios_usb_note)
#define HAKIOS_USB_REATTACH     _IO('u', 6)

static int port = -1;
static uint32_t generation;             /* the port's session these packets are of */
static int generation_known = 1;

static void
host_here(int here)
{
	if (port >= 0 && ioctl(port, HAKIOS_USB_HOST, &here) != 0) {
		fprintf(stderr, "usbmux: HAKIOS_USB_HOST: %s\n", strerror(errno));
	}
}

#define LOCKDOWN_PORT   62078
#define RX_BUFFER_BYTES (256 * 1024)
#define PACKET_MAX      4096                    /* the kernel's DWC3_PACKET_MAX: one USB transfer */
#define HEADER_V1       8
#define HEADER_V2       16
#define PAYLOAD_MAX     (PACKET_MAX - HEADER_V2 - (int)sizeof(struct tcphdr))
#define CONNS           64
#define TO_SOCKET       (256 * 1024)            /* what the computer sent, not yet taken by the socket */

enum { PROTO_VERSION = 0, PROTO_CONTROL = 1, PROTO_SETUP = 2, PROTO_TCP = IPPROTO_TCP };

struct conn {
	int fd;                         /* -1: free */
	uint16_t host_port, port;       /* the computer's port, ours */
	uint32_t seq;                   /* the next byte we send */
	uint32_t host_next;             /* the next byte we expect from the computer (what we acknowledge) */
	uint32_t host_acked;            /* how far the computer has acknowledged ours */
	uint32_t host_window;           /* the room the computer said it has */
	uint8_t *out;                   /* TO_SOCKET bytes: from the computer, for the socket */
	uint32_t out_used;
	uint32_t window_said;           /* the room we last told the computer of */
	struct usb_plist_stream from_host, to_host;
};

static int v2;                          /* the 16-byte header (from the setup packet on) */
static uint16_t tx_seq, rx_seq;
static struct conn conns[CONNS];
static unsigned verbose = 1;
static unsigned long packets_in, packets_out;
static unsigned session_packets_in;     /* (the first few of each session shown) */
static bool trust_retry;
static bool amds;
static bool amds_lockdown_refused;
static bool amds_lockdown_reattached;
static struct usb_pair_retry pair_retry;

static void tell(int to_kernel, const char *format, va_list list) __printflike(2, 0);

/* Send protocol milestones to the kernel's USB log, without packet contents. */
static void
tell(int to_kernel, const char *format, va_list list)
{
	struct hakios_usb_note note = { 0 };
	size_t prefix = 0;
	va_list again;

	if (trust_retry) {
		struct timeval now;
		struct tm local;

		if (gettimeofday(&now, NULL) == 0 && localtime_r(&now.tv_sec, &local)) {
			prefix = (size_t)snprintf(note.text, sizeof(note.text), "%02d:%02d:%02d.%03d ",
			    local.tm_hour, local.tm_min, local.tm_sec, (int)(now.tv_usec / 1000));
		}
	}
	va_copy(again, list);
	vsnprintf(note.text + prefix, sizeof(note.text) - prefix, format, again);
	va_end(again);
	if (!to_kernel || port < 0 || ioctl(port, HAKIOS_USB_NOTE, &note) != 0) {
		fprintf(stderr, "usbmux: %s\n", note.text);
	}
}

static void say(const char *format, ...) __printflike(1, 2);
static void chat(const char *format, ...) __printflike(1, 2);

static void
say(const char *format, ...)
{
	va_list list;

	va_start(list, format);
	tell(1, format, list);
	va_end(list);
}

/*
 * A connection's opening and closing: the console and the file only. A computer opens one to lockdownd every second
 * or so (297 in four minutes, 2026-11-02): in the kernel's history of the port they pushed out what matters.
 */
static void
chat(const char *format, ...)
{
	va_list list;

	va_start(list, format);
	tell(0, format, list);
	va_end(list);
}

struct usb_plist_direction {
	uint16_t port;
	bool to_host;
};

static void
plist_seen(const char *description, enum usb_pair_reply reply, void *context)
{
	const struct usb_plist_direction *direction = context;

	say("plist on %u %s the computer: %s", direction->port, direction->to_host ? "to" : "from", description);
	if (direction->port != LOCKDOWN_PORT || !direction->to_host || reply == USB_PAIR_NONE) {
		return;
	}
	struct timespec now;
	bool pending = pair_retry.next != 0;

	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
		return;
	}
	usb_pair_observe(&pair_retry, reply, (uint64_t)now.tv_sec);
	if (pending && !pair_retry.next) {
		say("lockdown: Pair %s", reply == USB_PAIR_PROMPT ? "brought up the Trust dialog" :
		    reply == USB_PAIR_SUCCESS ? "was accepted" : "ended with another error");
	}
}

static void
peek_plist(struct conn *c, const uint8_t *data, size_t length, bool to_host)
{
	struct usb_plist_direction direction = { .port = c->port, .to_host = to_host };

	if (trust_retry && c->port != 2323) {
		usb_plist_feed(to_host ? &c->to_host : &c->from_host, data, length, plist_seen, &direction);
	}
}

/* Ask the host to retry. The system lockdownd still decides when to show Trust and accepts the user's response. */
static void
pair_nudge(void)
{
	struct timespec now;

	if (!pair_retry.next || clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
		return;
	}
	switch (usb_pair_check(&pair_retry, (uint64_t)now.tv_sec)) {
	case USB_PAIR_NOTIFY:
		if (notify_post("com.apple.mobile.lockdown.request_pair") == NOTIFY_STATUS_OK) {
			say("lockdown: request_pair posted after PasswordProtected");
		} else {
			say("lockdown: request_pair could not be posted");
		}
		break;
	case USB_PAIR_EXPIRED:
		say("lockdown: Pair retry window expired");
		break;
	case USB_PAIR_NOT_DUE:
		break;
	}
}

static uint32_t
be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void
put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* One packet to the computer: our header, then the protocol's header and data, in one write (one transfer). */
static int
send_packet(uint32_t protocol, const void *header, size_t header_len, const void *data, size_t data_len, int force_v1)
{
	uint8_t packet[PACKET_MAX];
	size_t hdr = (v2 && !force_v1) ? HEADER_V2 : HEADER_V1, total = hdr + header_len + data_len;

	if (total > sizeof(packet)) {
		say("a packet of %zu bytes is more than a transfer: not sent", total);
		return -1;
	}
	put32(packet, protocol);
	put32(packet + 4, (uint32_t)total);
	if (hdr == HEADER_V2) {
		put32(packet + 8, 0xfeedface);
		packet[12] = (uint8_t)(tx_seq >> 8); packet[13] = (uint8_t)tx_seq;
		packet[14] = (uint8_t)(rx_seq >> 8); packet[15] = (uint8_t)rx_seq;
		tx_seq++;
	}
	if (header_len) {
		memcpy(packet + hdr, header, header_len);
	}
	if (data_len) {
		memcpy(packet + hdr + header_len, data, data_len);
	}
	for (;;) {
		ssize_t w = write(port, packet, total);

		if (w == (ssize_t)total) {
			packets_out++;
			return 0;
		}
		if (w < 0 && errno == EINTR) {
			continue;
		}
		say("write to the port: %s", w < 0 ? strerror(errno) : "short");
		return -1;
	}
}

static uint32_t
room(const struct conn *c)
{
	return TO_SOCKET - c->out_used;
}

static int
send_tcp(struct conn *c, uint16_t host_port, uint16_t our_port, uint32_t seq, uint32_t ack, uint8_t flags, const void *data,
    size_t len)
{
	struct tcphdr th;

	memset(&th, 0, sizeof(th));
	th.th_sport = htons(our_port);
	th.th_dport = htons(host_port);
	th.th_seq = htonl(seq);
	th.th_ack = htonl(ack);
	th.th_off = sizeof(th) / 4;
	th.th_flags = flags;
	th.th_win = htons((uint16_t)((c != NULL ? room(c) : 0) >> 8));
	if (c != NULL) {
		c->window_said = room(c);
	}
	return send_packet(PROTO_TCP, &th, sizeof(th), data, len, 0);
}

static void
conn_close(struct conn *c, int send_rst, const char *why)
{
	if (c->fd < 0) {
		return;
	}
	if (send_rst) {
		(void)send_tcp(NULL, c->host_port, c->port, c->seq, c->host_next, TH_RST, NULL, 0);
	}
	if (verbose) {
		chat("connection %u -> %u closed (%s)", c->host_port, c->port, why);
	}
	close(c->fd);
	c->fd = -1;
	free(c->out);
	usb_plist_reset(&c->from_host);
	usb_plist_reset(&c->to_host);
	c->out = NULL;
	c->out_used = 0;
}

static void
close_all(const char *why)
{
	pair_retry = (struct usb_pair_retry){ 0 };
	for (int i = 0; i < CONNS; i++) {
		conn_close(&conns[i], 0, why);
	}
}

static struct conn *
find(uint16_t host_port, uint16_t our_port)
{
	for (int i = 0; i < CONNS; i++) {
		if (conns[i].fd >= 0 && conns[i].host_port == host_port && conns[i].port == our_port) {
			return &conns[i];
		}
	}
	return NULL;
}

/* The computer opens a connection to one of our ports: a socket to 127.0.0.1 on it, SYN|ACK, or RST. */
static void
tcp_open(const struct tcphdr *th)
{
	uint16_t host_port = ntohs(th->th_sport), our_port = ntohs(th->th_dport);
	struct conn *c = find(host_port, our_port), *slot = NULL;
	struct sockaddr_in to = { .sin_len = sizeof(to), .sin_family = AF_INET, .sin_port = htons(our_port),
		                  .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int fd, one = 1;

	if (c != NULL) {
		conn_close(c, 0, "opened again");
	}
	for (int i = 0; i < CONNS && slot == NULL; i++) {
		if (conns[i].fd < 0) {
			slot = &conns[i];
		}
	}
	/*
	 * TCP to 127.0.0.1, as an iPhone's AppleUSBDeviceMux connects: lockdownd takes such a connection for one
	 * over USB when its peer is the kernel (TCP_PEER_PID 0), which the kernel says of this process (the
	 * holder of the iPhone port, bsd/netinet/tcp_usrreq.c of the device patch). Its unix socket,
	 * /var/run/lockdown.sock, is for programs on the phone and wants entitlements of them.
	 */
	fd = slot != NULL ? socket(AF_INET, SOCK_STREAM, 0) : -1;
	if (fd >= FD_SETSIZE) {
		close(fd);
		fd = -1;
		errno = EMFILE;
	}
	if (fd >= 0 && connect(fd, (struct sockaddr *)&to, sizeof(to)) != 0) {
		int failed = errno;

		close(fd);
		fd = -1;
		errno = failed;
	}
	if (fd < 0) {
		if (amds && our_port == LOCKDOWN_PORT && slot != NULL && errno == ECONNREFUSED) {
			amds_lockdown_refused = true;
		}
		say("connection %u -> %u refused (%s)", host_port, our_port, slot == NULL ? "too many" : strerror(errno));
		(void)send_tcp(NULL, host_port, our_port, 0, ntohl(th->th_seq) + 1, TH_RST, NULL, 0);
		return;
	}
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	memset(slot, 0, sizeof(*slot));
	slot->fd = fd;
	slot->host_port = host_port;
	slot->port = our_port;
	slot->seq = 0;
	slot->host_next = ntohl(th->th_seq) + 1;
	slot->host_acked = 0;
	slot->host_window = (uint32_t)ntohs(th->th_win) << 8;
	slot->out = malloc(TO_SOCKET);
	if (slot->out == NULL) {
		conn_close(slot, 1, "no memory");
		return;
	}
	if (our_port == LOCKDOWN_PORT) {
		amds_lockdown_refused = false;
		host_here(1);   /* (said again: lockdownd may have begun to listen for it after the first time) */
	}
	(void)send_tcp(slot, host_port, our_port, slot->seq, slot->host_next, TH_SYN | TH_ACK, NULL, 0);
	slot->seq++;            /* (the SYN counts one) */
	slot->host_acked = slot->seq;
	if (verbose) {
		chat("connection %u -> %u (127.0.0.1:%u) open", host_port, our_port, our_port);
	}
}

/* What the computer sent waits in out until the socket takes it. */
static int
flush_to_socket(struct conn *c)
{
	while (c->out_used > 0) {
		ssize_t w = write(c->fd, c->out, c->out_used);

		if (w < 0) {
			if (errno == EAGAIN || errno == EINTR) {
				return 0;
			}
			return -1;
		}
		memmove(c->out, c->out + w, c->out_used - (uint32_t)w);
		c->out_used -= (uint32_t)w;
	}
	return 0;
}

static void
tcp_input(const uint8_t *p, size_t len)
{
	const struct tcphdr *th = (const struct tcphdr *)(const void *)p;
	size_t off;
	struct conn *c;
	uint16_t host_port, our_port;

	if (len < sizeof(struct tcphdr)) {
		return;
	}
	off = (size_t)th->th_off * 4;
	if (off < sizeof(struct tcphdr) || off > len) {
		off = sizeof(struct tcphdr);
	}
	host_port = ntohs(th->th_sport);
	our_port = ntohs(th->th_dport);
	if (th->th_flags & TH_SYN) {
		tcp_open(th);
		return;
	}
	c = find(host_port, our_port);
	if (th->th_flags & TH_RST) {
		if (c != NULL) {
			conn_close(c, 0, "reset by the computer");
		}
		return;
	}
	if (c == NULL) {
		(void)send_tcp(NULL, host_port, our_port, 0, ntohl(th->th_seq), TH_RST, NULL, 0);
		return;
	}
	/* Windows may push host data. AMDS still requires bare ACK on device data. */
	if (th->th_flags != TH_ACK && !(amds && th->th_flags == (TH_ACK | TH_PUSH) && len > off)) {
		conn_close(c, 1, "flags not understood");
		return;
	}
	c->host_acked = ntohl(th->th_ack);
	c->host_window = (uint32_t)ntohs(th->th_win) << 8;
	if (len > off) {
		size_t n = len - off;

		if (n > room(c)) {
			conn_close(c, 1, "more than the window");
			return;
		}
		peek_plist(c, p + off, n, false);
		memcpy(c->out + c->out_used, p + off, n);
		c->out_used += (uint32_t)n;
		c->host_next += (uint32_t)n;
		if (flush_to_socket(c) != 0) {
			conn_close(c, 1, "the socket closed");
			return;
		}
		(void)send_tcp(c, c->host_port, c->port, c->seq, c->host_next, TH_ACK, NULL, 0);
	}
}

static void
packet_input(const uint8_t *p, size_t len, size_t hdr)
{
	uint32_t protocol = be32(p);

	packets_in++;
	if (session_packets_in++ < 6) {
		say("from the computer: protocol %u, %zu bytes", protocol, len);
	}
	if (hdr == HEADER_V2) {
		rx_seq = (uint16_t)(p[12] << 8 | p[13]);        /* the computer's tx_seq: what we have seen */
	}
	switch (protocol) {
	case PROTO_VERSION: {
		uint8_t answer[12];

		if (len < hdr + 8) {
			return;
		}
		close_all("a new session");
		/*
		 * The version the computer asks for, if we know it: Apple's own usbmuxd on Windows asks for 1.0 (2026-10-30),
		 * and after an answer of 2.0 it sent nothing more. 1: 8-byte headers throughout, no setup packet;
		 * 2: the setup packet, then 16-byte headers (libimobiledevice's device.c).
		 */
		uint32_t major = be32(p + hdr) == 1 ? 1 : 2;

		say("the computer's usbmux, version %u.%u: answered %u.0", be32(p + hdr), be32(p + hdr + 4), major);
		memset(answer, 0, sizeof(answer));
		put32(answer, major);
		put32(answer + 4, 0);
		v2 = 0;
		(void)send_packet(PROTO_VERSION, answer, sizeof(answer), NULL, 0, 1);
		host_here(1);           /* (lockdownd: a USB host is connected -- what lets it ask "Trust This Computer?") */
		break;
	}
	case PROTO_SETUP:
		/* from here on, 16-byte headers both ways; the computer counts from 0, and so do we */
		v2 = 1;
		tx_seq = 0;
		say("setup (%zu byte%s): the session is up", len - hdr, len - hdr == 1 ? "" : "s");
		break;
	case PROTO_CONTROL:
		break;
	case PROTO_TCP:
		tcp_input(p + hdr, len - hdr);
		break;
	default:
		say("a packet of protocol %u: not understood", protocol);
		break;
	}
}

/* What came from the port, cut into packets by their lengths. */
static void
port_input(uint8_t *buf, size_t *used)
{
	size_t at = 0;

	while (*used - at >= HEADER_V1) {
		uint32_t protocol = be32(buf + at), len = be32(buf + at + 4);
		size_t hdr = protocol == PROTO_VERSION || !v2 ? HEADER_V1 : HEADER_V2;

		if (len < hdr || len > RX_BUFFER_BYTES) {
			say("a packet of %u bytes (protocol %u): out of step, %zu bytes dropped", len, protocol, *used - at);
			at = *used;
			break;
		}
		if (*used - at < len) {
			break;
		}
		packet_input(buf + at, len, hdr);
		at += len;
	}
	memmove(buf, buf + at, *used - at);
	*used -= at;
}

/* A host that tried before launchd's listener was ready needs one new enumeration. */
static void
amds_check_lockdown(void)
{
	static time_t next_probe;
	struct timespec now;

	if (!amds_lockdown_refused || amds_lockdown_reattached ||
	    clock_gettime(CLOCK_MONOTONIC, &now) != 0 || now.tv_sec < next_probe) {
		return;
	}
	next_probe = now.tv_sec + 1;

	struct sockaddr_in to = {
		.sin_len = sizeof(to), .sin_family = AF_INET, .sin_port = htons(LOCKDOWN_PORT),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	int socket_fd = socket(AF_INET, SOCK_STREAM, 0);

	if (socket_fd < 0) {
		return;
	}
	bool listening = false;
	if (fcntl(socket_fd, F_SETFL, O_NONBLOCK) == 0) {
		if (connect(socket_fd, (struct sockaddr *)&to, sizeof(to)) == 0) {
			listening = true;
		} else if (errno == EINPROGRESS) {
			struct pollfd event = { .fd = socket_fd, .events = POLLOUT };
			int error = 0;
			socklen_t size = sizeof(error);

			listening = poll(&event, 1, 50) > 0 && (event.revents & POLLOUT) &&
			    getsockopt(socket_fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0;
		}
	}
	close(socket_fd);
	if (listening && ioctl(port, HAKIOS_USB_REATTACH) == 0) {
		amds_lockdown_reattached = true;
		say("AMDS: requested reattach after lockdownd started listening");
	}
}

/* Run before launchd binds the IPv4 lockdown socket on an otherwise bare RAM boot. */
static int
prepare_loopback(void)
{
	struct sockaddr_in address = {
		.sin_len = sizeof(address),
		.sin_family = AF_INET,
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	struct sockaddr_in mask = {
		.sin_len = sizeof(mask),
		.sin_family = AF_INET,
		.sin_addr.s_addr = htonl(IN_CLASSA_NET),
	};
	struct ifaliasreq request = { .ifra_name = "lo0" };
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	if (fd < 0) {
		perror("usbmux: loopback socket");
		return 1;
	}
	memcpy(&request.ifra_addr, &address, sizeof(address));
	memcpy(&request.ifra_mask, &mask, sizeof(mask));
	if (ioctl(fd, SIOCAIFADDR, &request) != 0 && errno != EEXIST) {
		perror("usbmux: assign loopback address");
		close(fd);
		return 1;
	}
	close(fd);
	return 0;
}

int
main(int argc, char **argv)
{
	static uint8_t in[RX_BUFFER_BYTES];
	size_t used = 0;
	struct hakios_usb_iphone ask = { 0 };

	if (argc == 2 && strcmp(argv[1], "--lockdownd") == 0) {
		/*
		 * Keep launchd's socket activation and the signing identity of lockdownd. lockdownd runs in every boot
		 * (Settings keeps the device name through it); our USB identity goes into it only with usb=3.
		 */
		if (hakios_usb_mode() != 3 || setenv("DYLD_INSERT_LIBRARIES", "/redwood/lib/libhakios.usbid.dylib", 1) == 0) {
			execl("/usr/libexec/lockdownd", "/usr/libexec/lockdownd", NULL);
		}
		perror("usbmux: exec lockdownd");
		return 1;
	}
	if (hakios_usb_mode() != 3) {
		return 0;
	}
	if (argc == 2 && strcmp(argv[1], "--prepare-loopback") == 0) {
		return prepare_loopback();
	}
	if (hakios_usb_read_udid(ask.serial) != 0) {
		fprintf(stderr, "usbmux: missing or invalid local USB identity\n");
		return 1;
	}
	char args[2048] = "";
	size_t args_size = sizeof(args);
	int amds_active = 0;
	size_t amds_size = sizeof(amds_active);
	amds = sysctlbyname("kern.hakios.usb_amds", &amds_active, &amds_size, NULL, 0) == 0 &&
	    amds_size == sizeof(amds_active) && amds_active == 1;
	trust_retry = sysctlbyname("kern.bootargs", args, &args_size, NULL, 0) == 0 &&
	    boot_arg_number(args, "usb_trust_retry=") == 1 && gnss_ram_var(args);
	signal(SIGPIPE, SIG_IGN);
	setvbuf(stderr, NULL, _IOLBF, 0);
	for (int i = 0; i < CONNS; i++) {
		conns[i].fd = -1;
	}
	port = open("/dev/hakios-usb", O_RDWR | O_CLOEXEC);
	if (port < 0 || port >= FD_SETSIZE) {
		say("cannot open /dev/hakios-usb for iPhone mode");
		return 1;
	}
	if (ioctl(port, HAKIOS_USB_IPHONE, &ask) != 0 && errno != EALREADY) {
		say("the kernel will not show an iPhone (%s)", strerror(errno));
		return 1;
	}
	say("USB serial ...%.4s: waiting for the host mux", ask.serial + HAKIOS_USB_UDID_LEN - 4);
	if (ioctl(port, HAKIOS_USB_GENERATION, &generation) != 0) {
		say("the kernel does not tell the port's sessions apart (%s): the cable must stay in", strerror(errno));
		generation_known = 0;
	}
	for (;;) {
		/*
		 * select(), not poll(): XNU's poll() takes no character device (it answers POLLNVAL at once), and with
		 * poll() this loop span without ever reading the port -- the computer's usbmux got no answer and let the
		 * device go after 15 s (2026-10-30). The rest is put into poll()'s terms for the code below.
		 */
		struct pollfd fds[1 + CONNS];
		struct conn *which[1 + CONNS];
		nfds_t n = 0;
		fd_set readable, writable;
		int top = port;
		struct timeval second = { 1, 0 };

		FD_ZERO(&readable);
		FD_ZERO(&writable);
		fds[n].fd = port;
		fds[n].events = POLLIN;
		fds[n].revents = 0;
		FD_SET(port, &readable);
		which[n++] = NULL;
		for (int i = 0; i < CONNS; i++) {
			struct conn *c = &conns[i];
			uint32_t in_flight;

			if (c->fd < 0) {
				continue;
			}
			in_flight = c->seq - c->host_acked;
			fds[n].fd = c->fd;
			fds[n].events = (c->host_window > in_flight ? POLLIN : 0) | (c->out_used ? POLLOUT : 0);
			fds[n].revents = 0;
			if (fds[n].events & POLLIN) {
				FD_SET(c->fd, &readable);
			}
			if (fds[n].events & POLLOUT) {
				FD_SET(c->fd, &writable);
			}
			top = c->fd > top ? c->fd : top;
			which[n++] = c;
		}
		if (select(top + 1, &readable, &writable, NULL, &second) < 0) {
			if (errno == EINTR) {
				continue;
			}
			say("select: %s", strerror(errno));
			return 1;
		}
		for (nfds_t k = 0; k < n; k++) {
			fds[k].revents = (FD_ISSET(fds[k].fd, &readable) ? POLLIN : 0) | (FD_ISSET(fds[k].fd, &writable) ? POLLOUT : 0);
		}
		uint32_t now;
		if (generation_known && ioctl(port, HAKIOS_USB_GENERATION, &now) == 0 && now != generation) {
			say("a new session of the port (%u -> %u): %zu bytes of the old one dropped", generation, now, used);
			generation = now;
			used = 0;
			close_all("the port's session is over");
			amds_lockdown_refused = false;
			v2 = 0;
			tx_seq = rx_seq = 0;
			session_packets_in = 0;
			host_here(0);
			n = 1;           /* all socket entries from this select() are stale */
		}
		if (fds[0].revents & POLLIN) {
			ssize_t r = read(port, in + used, sizeof(in) - used);

			if (r < 0 && errno != EINTR && errno != EAGAIN) {
				say("read from the port: %s", strerror(errno));
				return 1;
			}
			if (r > 0) {
				used += (size_t)r;
				port_input(in, &used);
			}
		}
		for (nfds_t k = 1; k < n; k++) {
			struct conn *c = which[k];

			if (c->fd < 0 || fds[k].fd != c->fd) {
				continue;       /* (closed, or its slot reused, while the packets were read) */
			}
			if (fds[k].revents & POLLOUT) {
				uint32_t before = room(c);

				if (flush_to_socket(c) != 0) {
					conn_close(c, 1, "the socket closed");
					continue;
				}
				/* the window opened by much since the computer last heard: say so */
				if (room(c) > before && room(c) - c->window_said >= TO_SOCKET / 4) {
					(void)send_tcp(c, c->host_port, c->port, c->seq, c->host_next, TH_ACK, NULL, 0);
				}
			}
			if (fds[k].revents & (POLLIN | POLLHUP | POLLERR)) {
				uint8_t data[PAYLOAD_MAX];
				uint32_t in_flight = c->seq - c->host_acked;
				uint32_t can = c->host_window > in_flight ? c->host_window - in_flight : 0;
				ssize_t r;

				if (can == 0 && !(fds[k].revents & (POLLHUP | POLLERR))) {
					continue;
				}
				r = read(c->fd, data, can < sizeof(data) ? can : sizeof(data));
				if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
					conn_close(c, 1, r == 0 ? "the service closed it" : strerror(errno));
					continue;
				}
				if (r > 0) {
					if (send_tcp(c, c->host_port, c->port, c->seq, c->host_next, TH_ACK, data, (size_t)r) != 0) {
						conn_close(c, 0, "the port failed");
						continue;
					}
					peek_plist(c, data, (size_t)r, true);
					c->seq += (uint32_t)r;
				}
			}
		}
		pair_nudge();
		amds_check_lockdown();
	}
}
