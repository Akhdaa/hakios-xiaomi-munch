/*
 * Based on printlndarling/hakios-thyme c7511a7 (devices/thyme/tools/lockdown-usb.c)
 * Based on printlndarling/hakios-thyme 0ced500 (devices/thyme/tools/lockdown-usb.c)
 * Based on printlndarling/hakios-thyme 0ced500 (userland/src/hdb_network.h)
 * Stock lockdownd hands diagnosticd an admitted connection on a negotiated port.
 * Replace only its syslog callback on the opted-in USB boot.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include "usb_identity.h"
#include "syslog-kmsg.h"

typedef struct _lockdown_connection *lockdown_connection;
typedef void (^lockdown_handler)(lockdown_connection, CFDictionaryRef);
extern void lockdown_checkin_xpc(const char *, CFDictionaryRef, dispatch_queue_t, lockdown_handler);
extern bool lockdown_connection_is_usb(lockdown_connection);
extern void *lockdown_get_securecontext(lockdown_connection);
extern int lockdown_get_socket(lockdown_connection);
extern void lockdown_disconnect(lockdown_connection);
extern ssize_t lockdown_send(lockdown_connection, const void *, size_t);

static bool
wifi_address(char *text, size_t capacity)
{
	struct ifaddrs *interfaces;
	if (getifaddrs(&interfaces) != 0) return false;
	bool found = false;
	for (const struct ifaddrs *it = interfaces; it; it = it->ifa_next) {
		if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET ||
		    !(it->ifa_flags & IFF_UP) || strcmp(it->ifa_name, "en0") != 0) continue;
		struct in_addr local = ((struct sockaddr_in *)it->ifa_addr)->sin_addr;
		if (local.s_addr != INADDR_ANY && inet_ntop(AF_INET, &local, text, capacity)) {
			found = true;
			break;
		}
	}
	freeifaddrs(interfaces);
	return found;
}

static bool
send_all(lockdown_connection connection, const void *data, size_t size)
{
	const char *p = data;
	while (size) {
		ssize_t n = lockdown_send(connection, p, size);
		if (n <= 0 || (size_t)n > size) return false;
		p += n;
		size -= n;
	}
	return true;
}

static void
stream_log(lockdown_connection connection)
{
	struct syslog_kmsg log;
	struct pollfd peer = { .fd = lockdown_get_socket(connection), .events = POLLIN };
	struct timeval timeout = { .tv_sec = 3 };
	int no_sigpipe = 1;
	if (peer.fd < 0 || !lockdown_get_securecontext(connection) ||
	    setsockopt(peer.fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) ||
	    setsockopt(peer.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) ||
	    !syslog_kmsg_begin(&log)) return;
	char address[INET_ADDRSTRLEN], greeting[64];
	int length = snprintf(greeting, sizeof(greeting), "HakiOS munch USB syslog/1 %s\n",
	    wifi_address(address, sizeof(address)) ? address : "-");
	if (!send_all(connection, greeting, (size_t)length + 1)) return;

	uint8_t output[16384];
	for (;;) {
		int n = syslog_kmsg_read(&log, output, sizeof(output));
		if (n < 0 || (n && !send_all(connection, output, (size_t)n))) break;
		/* This service has no client commands. Readability also signals a closed peer. */
		int ready;
		do {
			ready = poll(&peer, 1, n ? 0 : 250);
		} while (ready < 0 && errno == EINTR);
		if (ready != 0) break;
	}
}

static void
usb_checkin(const char *name, CFDictionaryRef options, dispatch_queue_t queue, lockdown_handler original)
{
	if (strcmp(name, "com.apple.syslog_relay") != 0) {
		lockdown_checkin_xpc(name, options, queue, original);
		return;
	}
	lockdown_checkin_xpc(name, options, queue, ^(lockdown_connection connection, CFDictionaryRef info) {
		/* diagnosticd can register before the controller is ready. Check each connection. */
		if (!lockdown_connection_is_usb(connection) || hakios_usb_mode() != 3 || !syslog_kmsg_available()) {
			original(connection, info);
			return;
		}
		dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
			stream_log(connection);
			lockdown_disconnect(connection);
		});
	});
}

__attribute__((used, section("__DATA,__interpose")))
static const struct {
	__typeof__(&lockdown_checkin_xpc) replacement, original;
} syslog_interpose = { usb_checkin, lockdown_checkin_xpc };
