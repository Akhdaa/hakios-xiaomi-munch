/* Based on printlndarling/hakios-thyme c7511a7 (devices/thyme/tools/test-usbmux-wire.c) */
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int service_pipe[2], host_pipe[2];
static uint16_t offered_port;

static int
open_socket(int domain, int type, int protocol)
{
	assert(domain == AF_INET && type == SOCK_STREAM && protocol == 0);
	return dup(service_pipe[1]);
}

static int
connect_socket(int fd, const struct sockaddr *address, socklen_t length)
{
	(void)fd;
	assert(length == sizeof(struct sockaddr_in));
	const struct sockaddr_in *peer = (const void *)address;
	assert(peer->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
	if (ntohs(peer->sin_port) == offered_port) return 0;
	errno = ECONNREFUSED;
	return -1;
}

#define socket open_socket
#define connect connect_socket
#include "usbmux-host.inc"

static const uint8_t version[] = {
	0, 0, 0, 0, 0, 0, 0, 20, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0,
};
static const uint8_t syn[] = {
	0, 0, 0, 6, 0, 0, 0, 28, 0xc0, 0, 0xf2, 0x7e,
	0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0x50, 2, 0x02, 0, 0, 0, 0, 0,
};

static void
tcp(uint16_t dest, uint8_t flags, const uint8_t *payload, size_t length)
{
	uint8_t packet[512];
	assert(length <= sizeof(packet) - sizeof(syn));
	memcpy(packet, syn, sizeof(syn));
	put32(packet + 4, sizeof(syn) + length);
	put32(packet + 12, flags == TH_SYN ? UINT32_MAX : 0);
	put32(packet + 16, 1);
	packet[10] = dest >> 8;
	packet[11] = (uint8_t)dest;
	packet[21] = flags;
	if (length) memcpy(packet + sizeof(syn), payload, length);
	size_t used = sizeof(syn) + length;
	port_input(packet, &used);
	assert(used == 0);
}

static void
expect_flags(uint8_t flags)
{
	uint8_t reply[sizeof(syn)];
	assert(read(host_pipe[0], reply, sizeof(reply)) == sizeof(reply));
	assert(reply[21] == flags);
}

int
main(void)
{
	uint8_t packet[64];
	assert(pipe(host_pipe) == 0 && pipe(service_pipe) == 0);
	port = host_pipe[1];
	for (unsigned i = 0; i < CONNS; i++) conns[i].fd = -1;
	amds = true;
	memcpy(packet, version, sizeof(version));
	size_t used = 7;
	port_input(packet, &used);
	assert(used == 7);
	used = sizeof(version);
	port_input(packet, &used);
	assert(used == 0 && read(host_pipe[0], packet, sizeof(packet)) == sizeof(version));
	assert(memcmp(packet, version, sizeof(version)) == 0);

	offered_port = LOCKDOWN_PORT;
	tcp(LOCKDOWN_PORT, TH_SYN, NULL, 0);
	expect_flags(TH_SYN | TH_ACK);
	tcp(62084, TH_SYN, NULL, 0);
	expect_flags(TH_RST);

	/* Stock lockdown hands the host a dynamic service port. */
	offered_port = 49153;
	tcp(offered_port, TH_SYN, NULL, 0);
	expect_flags(TH_SYN | TH_ACK);
	const uint8_t tls[] = {22, 3, 1, 0, 1, 42};
	tcp(offered_port, TH_ACK | TH_PUSH, tls, sizeof(tls));
	expect_flags(TH_ACK);
	assert(read(service_pipe[0], packet, sizeof(packet)) == sizeof(tls));
	assert(memcmp(packet, tls, sizeof(tls)) == 0);
	struct conn *c = find(0xc000, offered_port);
	assert(c && send_tcp(c, c->host_port, c->port, c->seq, c->host_next, TH_ACK, tls, sizeof(tls)) == 0);
	assert(read(host_pipe[0], packet, sizeof(packet)) == sizeof(syn) + sizeof(tls));
	assert(memcmp(packet + sizeof(syn), tls, sizeof(tls)) == 0);
	tcp(offered_port, TH_RST, NULL, 0);
	assert(!find(0xc000, offered_port) && find(0xc000, LOCKDOWN_PORT));
	close_all("replug");
	assert(!find(0xc000, LOCKDOWN_PORT));
	puts("usbmux wire passed");
}
