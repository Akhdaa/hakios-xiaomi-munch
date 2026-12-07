/*
 * Feed SDX55 GNSS fixes to locationd through CLSimulationManager. The fixes are real and CoreLocation
 * marks their source as simulated. Join the session opened by munch_modem_loc=1.
 * Ported from xiongnemo/hakios-alioth (gnss_feed.m, 2968e4c and b0b440c), MIT.
 * Copyright (c) 2025-2026 the HakiOS authors.
 */
#import <CoreLocation/CoreLocation.h>
#import <Foundation/Foundation.h>
#import <objc/message.h>
#include <math.h>
#include <netdb.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "gnss_bootargs.h"
#include "../../xnu/files/bsd/sys/hakios.gnss.h"

#define GNSS_SYSCTL "kern.hakios.gnss"
#define SEED_BUNDLE @"/redwood/LocationBundles/HakiosGNSS.bundle"
#define FIX_TIMEOUT 15
#define WAIT_SESSION 180
#define SEED_MORE 20
#define SEED_REAUTH 5

@protocol HKLocationSimulation
- (void)clearSimulatedLocations;
- (void)appendSimulatedLocation:(CLLocation *)location;
- (void)startLocationSimulation;
- (void)stopLocationSimulation;
- (void)flush;
- (void)setLocationDeliveryBehavior:(uint8_t)behavior;
- (void)setLocationRepeatBehavior:(uint8_t)behavior;
@end

/* Console only. All diagnostics omit coordinates and device or network identities. */
static void
say(const char *format, ...) __printflike(1, 2);

static void
say(const char *format, ...)
{
	va_list arguments;

	va_start(arguments, format);
	vfprintf(stdout, format, arguments);
	va_end(arguments);
}

@interface HKSeedSource : NSObject <CLLocationManagerDelegate>
@property (nonatomic, strong) CLLocationManager *manager;
@property (nonatomic) unsigned reauthorizations;
@property (nonatomic) unsigned seconds;
@property (nonatomic) unsigned errors;
@property (nonatomic) double lastAccuracy;
- (BOOL)start;
- (void)stopBecause:(const char *)why;
@end

static void
authorize_seed(const char *why)
{
	Class cls = CLLocationManager.class;
	SEL by_type = sel_registerName("setAuthorizationStatusByType:forBundlePath:");
	SEL by_permission = sel_registerName("setAuthorizationStatus:forBundlePath:");
	SEL status = sel_registerName("authorizationStatusForBundlePath:");

	if ([cls respondsToSelector:by_type]) {
		((void (*)(id, SEL, int, id))objc_msgSend)(cls, by_type, kCLAuthorizationStatusAuthorizedAlways, SEED_BUNDLE);
	}
	if ([cls respondsToSelector:by_permission]) {
		((void (*)(id, SEL, BOOL, id))objc_msgSend)(cls, by_permission, YES, SEED_BUNDLE);
	}
	if ([cls respondsToSelector:status]) {
		say("gnss_feed: seed authorization %d after %s\n",
		    ((int (*)(id, SEL, id))objc_msgSend)(cls, status, SEED_BUNDLE), why);
	}
}

@implementation HKSeedSource

- (BOOL)start
{
	Class cls = CLLocationManager.class;
	SEL selector = sel_registerName("initWithEffectiveBundlePath:delegate:onQueue:");
	if (![[NSFileManager defaultManager] fileExistsAtPath:SEED_BUNDLE] || ![cls instancesRespondToSelector:selector]) {
		return NO;
	}
	self.manager = ((id (*)(id, SEL, id, id, id))objc_msgSend)([cls alloc], selector, SEED_BUNDLE, self,
	    dispatch_get_main_queue());
	if (self.manager == nil) {
		return NO;
	}
	authorize_seed("starting");
	self.manager.desiredAccuracy = kCLLocationAccuracyHundredMeters;
	[self.manager startUpdatingLocation];
	if (self.seconds > 0) {
		unsigned seconds = self.seconds;

		say("gnss_feed: seed: requesting Wi-Fi locations for up to %u s\n", seconds);
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)seconds * NSEC_PER_SEC),
		    dispatch_get_main_queue(), ^{
			[self stopBecause:"request window expired"];
		});
	}
	return YES;
}

- (void)stopBecause:(const char *)why
{
	CLLocationManager *manager = self.manager;

	if (manager == nil) {
		return;
	}
	self.manager = nil;
	manager.delegate = nil;
	[manager stopUpdatingLocation];
	say("gnss_feed: seed: %s, Wi-Fi location updates stopped\n", why);
}

- (void)locationManagerDidChangeAuthorization:(CLLocationManager *)manager
{
	CLAuthorizationStatus status = manager.authorizationStatus;

	if (manager == self.manager && (status == kCLAuthorizationStatusNotDetermined || status == kCLAuthorizationStatusDenied) &&
	    [CLLocationManager locationServicesEnabled] && self.reauthorizations < SEED_REAUTH) {
		self.reauthorizations++;
		authorize_seed("authorization was withdrawn");
	}
}

- (void)locationManager:(CLLocationManager *)manager didFailWithError:(NSError *)error
{
	if (manager == self.manager && self.errors < 6) {
		self.errors++;
		say("gnss_feed: seed: no Wi-Fi location yet (code %ld)\n", (long)error.code);
	}
}

- (void)locationManager:(CLLocationManager *)manager didUpdateLocations:(NSArray<CLLocation *> *)locations
{
	if (manager != self.manager) {
		return;
	}
	for (CLLocation *location in locations) {
		CLLocationCoordinate2D coord = location.coordinate;
		float accuracy = (float)location.horizontalAccuracy;
		NSTimeInterval age = -location.timestamp.timeIntervalSinceNow;
		NSTimeInterval timestamp = location.timestamp.timeIntervalSince1970;

		if (location.sourceInformation.isSimulatedBySoftware || location.sourceInformation.isProducedByAccessory ||
		    !CLLocationCoordinate2DIsValid(coord) || !isfinite(accuracy) || accuracy <= 0 || accuracy > 5000 ||
		    !isfinite(timestamp) || timestamp < 1 || !isfinite(age) || age < -5 || age > 60 ||
		    (self.lastAccuracy > 0 && accuracy > self.lastAccuracy / 2)) {
			continue;
		}
		struct munch_gnss_seed seed = { .utc_ms = (uint64_t)(timestamp * 1000) };
		memcpy(&seed.latitude_bits, &coord.latitude, sizeof(coord.latitude));
		memcpy(&seed.longitude_bits, &coord.longitude, sizeof(coord.longitude));
		memcpy(&seed.accuracy_bits, &accuracy, sizeof(accuracy));
		if (sysctlbyname("kern.hakios.gnss_seed", NULL, NULL, &seed, sizeof(seed)) == 0) {
			bool first = self.lastAccuracy == 0;

			self.lastAccuracy = accuracy;
			say("gnss_feed: seed: queued a CoreLocation position, +-%.0f m\n", accuracy);
			if (first && self.seconds > 0) {
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, SEED_MORE * NSEC_PER_SEC),
				    dispatch_get_main_queue(), ^{
					[self stopBecause:"20 s since first accepted seed"];
				});
			}
		} else if (self.errors < 6) {
			self.errors++;
			say("gnss_feed: seed: kernel refused the input (error %d)\n", errno);
		}
	}
}

@end

static volatile sig_atomic_t stopping;

static void
stop_signal(int sig)
{
	(void)sig;
	stopping = 1;
}

static float
f32(uint32_t bits)
{
	float value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

static double
f64(uint64_t bits)
{
	double value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

static CLLocation *
location_from_fix(const struct munch_gnss *g)
{
	if (g->session_status != 0 ||
	    (g->valid & (GNSS_V_POSITION | GNSS_V_ACCURACY)) != (GNSS_V_POSITION | GNSS_V_ACCURACY)) {
		return nil;
	}
	CLLocationCoordinate2D position = { f64(g->latitude_bits), f64(g->longitude_bits) };
	float accuracy = f32(g->accuracy_bits);
	if (!CLLocationCoordinate2DIsValid(position) || !isfinite(accuracy) || accuracy <= 0 || accuracy >= 100000) {
		return nil;
	}

	float altitude = 0, vertical = -1, speed = -1, heading = -1;
	if (g->valid & (GNSS_V_ALTITUDE_MSL | GNSS_V_ALTITUDE_ELL)) {
		altitude = f32(g->valid & GNSS_V_ALTITUDE_MSL ? g->altitude_msl_bits : g->altitude_ellipsoid_bits);
		vertical = g->valid & GNSS_V_VERTICAL ? f32(g->vertical_bits) : -1;
	}
	if (g->valid & GNSS_V_SPEED) {
		speed = f32(g->speed_bits);
	}
	if (g->valid & GNSS_V_HEADING) {
		heading = f32(g->heading_bits);
	}
	return [[CLLocation alloc] initWithCoordinate:position altitude:isfinite(altitude) ? altitude : 0
	    horizontalAccuracy:accuracy verticalAccuracy:isfinite(vertical) && vertical >= 0 ? vertical : -1
	    course:isfinite(heading) && heading >= 0 && heading < 360 ? heading : -1
	    speed:isfinite(speed) && speed >= 0 ? speed : -1 timestamp:[NSDate date]];
}

static void
stop_simulation(id<HKLocationSimulation> simulator)
{
	[simulator stopLocationSimulation];
	[simulator clearSimulatedLocations];
	if ([(id)simulator respondsToSelector:@selector(flush)]) {
		[simulator flush];
	}
}

static bool
read_assist_status(const char *name, uint32_t *state)
{
	size_t length = sizeof(*state);

	return sysctlbyname(name, state, &length, NULL, 0) == 0 && length == sizeof(*state);
}

/* Bound the response during download. Ephemeral sessions keep the orbit data in RAM. */
@interface HKXtraDownload : NSObject <NSURLSessionDataDelegate>
@property (nonatomic, strong) NSMutableData *body;
@property (nonatomic, strong) dispatch_semaphore_t done;
@property (nonatomic) NSInteger status;
@property (nonatomic) NSInteger errorCode;
@property (nonatomic) BOOL tooLarge;
@end

@implementation HKXtraDownload

- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task
 didReceiveResponse:(NSURLResponse *)response completionHandler:(void (^)(NSURLSessionResponseDisposition))completion
{
	(void)session;
	(void)task;
	self.status = [response isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse *)response).statusCode : 0;
	completion(self.status == 200 && response.expectedContentLength <= GNSS_XTRA_MAX ?
	    NSURLSessionResponseAllow : NSURLSessionResponseCancel);
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
 willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request
 completionHandler:(void (^)(NSURLRequest *))completion
{
	(void)session;
	(void)task;
	(void)response;
	NSArray<NSString *> *hosts = @[@"xtrapath1.izatcloud.net", @"xtrapath2.izatcloud.net", @"xtrapath3.izatcloud.net"];
	completion([request.URL.scheme isEqualToString:@"https"] && [hosts containsObject:request.URL.host] ? request : nil);
}

- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)data
{
	(void)session;
	if (data.length > GNSS_XTRA_MAX - self.body.length) {
		self.tooLarge = YES;
		[task cancel];
		return;
	}
	[self.body appendData:data];
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error
{
	(void)session;
	(void)task;
	self.errorCode = error.code;
	dispatch_semaphore_signal(self.done);
}

@end

/* Rotate through Qualcomm's HTTPS mirrors as networking comes up. */
static void
xtra_fetch(NSString *file)
{
	const char *sysctl = "kern.hakios.gnss_xtra";
	uint32_t state;

	if (!read_assist_status(sysctl, &state) || state != GNSS_XTRA_WAITING) {
		return;
	}
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		for (unsigned attempt = 0; attempt < 300; attempt++) {
			@autoreleasepool {
				uint32_t current;

				if (!read_assist_status(sysctl, &current) || current != GNSS_XTRA_WAITING) {
					return;
				}
				unsigned mirror = attempt % 3 + 1;
				NSURL *url = [NSURL URLWithString:[NSString stringWithFormat:@"https://xtrapath%u.izatcloud.net/%@",
				    mirror, file]];
				NSURLSessionConfiguration *config = NSURLSessionConfiguration.ephemeralSessionConfiguration;
				HKXtraDownload *download = [HKXtraDownload new];
				download.body = [NSMutableData data];
				download.done = dispatch_semaphore_create(0);
				config.timeoutIntervalForRequest = 20;
				config.timeoutIntervalForResource = 30;
				NSURLSession *session = [NSURLSession sessionWithConfiguration:config delegate:download delegateQueue:nil];
				[[session dataTaskWithURL:url] resume];
				bool completed = dispatch_semaphore_wait(download.done,
				    dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) == 0;
				[session invalidateAndCancel];
				if (completed && !download.tooLarge && download.errorCode == 0 && download.status == 200 &&
				    download.body.length >= 1024) {
					NSData *body = download.body;

					if (sysctlbyname(sysctl, NULL, NULL, (void *)body.bytes, body.length) == 0) {
						say("gnss_feed: XTRA: %lu bytes queued (mirror %u, attempt %u)\n",
						    (unsigned long)body.length, mirror, attempt + 1);
					} else {
						say("gnss_feed: XTRA: kernel refused the input (error %d)\n", errno);
					}
					return;
				}
				if (attempt < 3 || attempt % 10 == 0) {
					say("gnss_feed: XTRA: mirror %u attempt %u, HTTP %ld, error %ld; retrying in 3 s\n",
					    mirror, attempt + 1, completed ? (long)download.status : 0,
					    completed ? (long)download.errorCode : (long)ETIMEDOUT);
				}
			}
			sleep(3);
		}
		say("gnss_feed: XTRA: unavailable, acquisition continues\n");
	});
}

static uint32_t
read_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static bool
sntp_reply(const uint8_t reply[48], const uint8_t transmit[8], uint64_t rtt_ms, struct munch_gnss_time *out)
{
	const uint64_t ntp_epoch = 2208988800ull;
	uint64_t secs = read_be32(reply + 40);
	uint32_t frac = read_be32(reply + 44);
	unsigned version = (reply[0] >> 3) & 7;

	if ((reply[0] >> 6) == 3 || (reply[0] & 7) != 4 || (version != 3 && version != 4) ||
	    reply[1] == 0 || reply[1] > 15 || memcmp(transmit, reply + 24, 8) != 0 ||
	    (secs == 0 && frac == 0) || rtt_ms >= 3000) {
		return false;
	}
	/* Unfold the NTP era across 2036 using the supported UTC range. */
	if (secs < ntp_epoch + GNSS_TIME_MIN_MS / 1000) {
		secs += 1ull << 32;
	}
	uint64_t utc_ms = (secs - ntp_epoch) * 1000 + ((uint64_t)frac * 1000 >> 32) + rtt_ms / 2;
	if (utc_ms < GNSS_TIME_MIN_MS || utc_ms >= GNSS_TIME_MAX_MS) {
		return false;
	}
	*out = (struct munch_gnss_time){ .utc_ms = utc_ms, .uncertainty_ms = (uint32_t)(rtt_ms / 2 + 20) };
	return true;
}

/* The network time is for LOC. It never sets the host wall clock. */
static bool
sntp_once(const char *host, struct munch_gnss_time *out)
{
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *address = NULL;
	uint8_t request[48] = { 0x23 }, reply[49];
	struct timeval timeout = { 2, 0 };
	bool ok = false;

	if (getaddrinfo(host, "123", &hints, &address) != 0 || address == NULL) {
		return false;
	}
	int fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
	if (fd >= 0) {
		/* Connect to filter the peer; require the server to echo this request's transmit field. */
		arc4random_buf(request + 40, 8);
		if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
		    connect(fd, address->ai_addr, address->ai_addrlen) == 0) {
			uint64_t sent = clock_gettime_nsec_np(CLOCK_MONOTONIC);
			if (send(fd, request, sizeof(request), 0) == sizeof(request) && recv(fd, reply, sizeof(reply), 0) == 48) {
				uint64_t rtt_ms = (clock_gettime_nsec_np(CLOCK_MONOTONIC) - sent) / NSEC_PER_MSEC;

				ok = sntp_reply(reply, request + 40, rtt_ms, out);
			}
		}
		close(fd);
	}
	freeaddrinfo(address);
	return ok;
}

static void
time_fetch(void)
{
	const char *sysctl = "kern.hakios.gnss_time";
	uint32_t given;

	if (!read_assist_status(sysctl, &given) || given != 0) {
		return;
	}
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		for (unsigned attempt = 0; attempt < 200; attempt++) {
			uint32_t current;
			struct munch_gnss_time t = {0};

			if (!read_assist_status(sysctl, &current) || current != 0) {
				return;
			}
			if (sntp_once("time.apple.com", &t)) {
				if (sysctlbyname(sysctl, NULL, NULL, &t, sizeof(t)) == 0) {
					say("gnss_feed: network UTC queued, +-%u ms (attempt %u)\n", t.uncertainty_ms, attempt + 1);
				} else {
					say("gnss_feed: network UTC: kernel refused the input (error %d)\n", errno);
				}
				return;
			}
			if (attempt == 0) {
				say("gnss_feed: network UTC unavailable, retrying every 3 s while acquisition continues\n");
			}
			sleep(3);
		}
		say("gnss_feed: network UTC: no SNTP answer\n");
	});
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		char args[4096] = {0};
		size_t size = sizeof(args) - 1;
		int delivery = -1, repeat = -1, opt;
		NSString *xtra_file = @"xtra3grcej.bin";

		setvbuf(stdout, NULL, _IOLBF, 0);
		opterr = 0;
		while ((opt = getopt(argc, argv, "d:r:x:")) != -1) {
			if (opt == 'd' || opt == 'r') {
				char *end;
				long value = strtol(optarg, &end, 10);

				if (optarg[0] >= '0' && optarg[0] <= '9' && *end == '\0' && value >= 0 && value <= UINT8_MAX) {
					if (opt == 'd') {
						delivery = (int)value;
					} else {
						repeat = (int)value;
					}
					continue;
				}
			} else if (opt == 'x' && *optarg != '\0' && strlen(optarg) <= 127 &&
			    optarg[0] != '.' && optarg[strspn(optarg, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")] == '\0') {
				xtra_file = @(optarg);
				continue;
			}
			fputs("usage: gnss_feed [-d DELIVERY] [-r REPEAT] [-x XTRA_FILE]\n", stderr);
			return 64;
		}
		if (optind != argc) {
			return 64;
		}
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 ||
		    boot_arg_number(args, "munch_modem_loc=") == 0) {
			return 0;
		}
		/* gnss_seed_auth=S  Enables the RAM-only seed and waits up to S seconds for Location Services (default 0). */
		unsigned seed_wait = boot_arg_number(args, "gnss_seed_auth=");
		seed_wait = seed_wait > 120 ? 120 : seed_wait;
		/* gnss_seed_for=N  Caps Wi-Fi updates at N seconds (default 120), or 20 s after the first accepted seed. */
		unsigned seed_for = boot_arg_number_default(args, "gnss_seed_for=", 120);
		/* gnss_still=N  Caps delivery to one fix every N seconds while stationary. */
		unsigned still = boot_arg_number(args, "gnss_still=");
		BOOL assist = boot_arg_number(args, "munch_modem_assist=") != 0;
		signal(SIGTERM, stop_signal);
		signal(SIGINT, stop_signal);
		Class cls = NSClassFromString(@"CLSimulationManager");
		id<HKLocationSimulation> simulator = [[cls alloc] init];
		if (simulator == nil || ![cls instancesRespondToSelector:@selector(startLocationSimulation)] ||
		    ![cls instancesRespondToSelector:@selector(stopLocationSimulation)] ||
		    ![cls instancesRespondToSelector:@selector(clearSimulatedLocations)] ||
		    ![cls instancesRespondToSelector:@selector(appendSimulatedLocation:)]) {
			say("gnss_feed: CoreLocation simulation unavailable\n");
			return 1;
		}
		if (delivery >= 0) {
			if (![(id)simulator respondsToSelector:@selector(setLocationDeliveryBehavior:)]) {
				return 1;
			}
			[simulator setLocationDeliveryBehavior:(uint8_t)delivery];
		}
		if (repeat >= 0) {
			if (![(id)simulator respondsToSelector:@selector(setLocationRepeatBehavior:)]) {
				return 1;
			}
			[simulator setLocationRepeatBehavior:(uint8_t)repeat];
		}
		NSTimeInterval started = NSProcessInfo.processInfo.systemUptime;
		__block NSTimeInterval last_fix = 0, seed_deadline = 0;
		__block NSTimeInterval bad_read_since = 0, last_fed = 0, said = 0;
		__block uint32_t reports = 0;
		__block unsigned fed = 0, held = 0, sessions = 0;
		__block float last_acc = 0, best_acc = INFINITY;
		__block BOOL active = NO, seed_started = NO, saw_session = NO;
		__block CLLocation *given = nil;
		HKSeedSource *seed = seed_wait && gnss_ram_var(args) ? [HKSeedSource new] : nil;
		seed.seconds = seed_for;

		__attribute__((objc_precise_lifetime)) dispatch_source_t timer =
		    dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 2, NSEC_PER_MSEC * 50);
		dispatch_source_set_event_handler(timer, ^{
			@autoreleasepool {
				struct munch_gnss state = {0};
				size_t length = sizeof(state);
				NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
				int result = sysctlbyname(GNSS_SYSCTL, &state, &length, NULL, 0);
				BOOL missing = result != 0 && errno == ENOENT;
				BOOL read_ok = result == 0 &&
				    length == sizeof(state) && state.size == sizeof(state) && state.version == MUNCH_GNSS_VERSION;

				if (read_ok) {
					bad_read_since = 0;
				} else if (bad_read_since == 0) {
					bad_read_since = now;
				}
				BOOL no_session = !saw_session && (missing || (read_ok && state.state == GNSS_OFF &&
				    now - started >= WAIT_SESSION));
				BOOL failed = bad_read_since != 0 && now - bad_read_since >= FIX_TIMEOUT;
				if (stopping || no_session || (read_ok && state.state == GNSS_ENDED) || failed) {
					[seed stopBecause:"feed ended"];
					if (active) {
						stop_simulation(simulator);
					}
					say("gnss_feed: %s, %u fixes delivered in %u stretches\n",
					    failed && !stopping && !no_session ? "GNSS snapshot unavailable" : "stopped", fed, sessions);
					exit(failed && !stopping && !no_session ? 1 : 0);
				}
				if (read_ok && state.state != GNSS_OFF && !saw_session) {
					saw_session = YES;
					/* Release a previous feed's simulation when rejoining its LOC session. */
					stop_simulation(simulator);
					if (assist) {
						xtra_fetch(xtra_file);
						time_fetch();
					}
				}
				if (read_ok && state.state == GNSS_RUNNING) {
					if (state.reports != reports) {
						reports = state.reports;
						uint64_t uptime_ms = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / NSEC_PER_MSEC;
						CLLocation *fix = uptime_ms >= state.updated_ms &&
						    uptime_ms - state.updated_ms < FIX_TIMEOUT * 1000 ? location_from_fix(&state) : nil;
						if (fix != nil) {
							[seed stopBecause:"modem has a fix"];
							seed_started = YES;
							double accuracy = fix.horizontalAccuracy;
							BOOL hold = still != 0 && active && given != nil && now - last_fed < still &&
							    fix.speed >= 0 && fix.speed < 0.5 && accuracy > given.horizontalAccuracy * 2 / 3 &&
							    [fix distanceFromLocation:given] < fmax(5, accuracy / 2);

							if (hold) {
								held++;
							} else {
								[simulator clearSimulatedLocations];
								[simulator appendSimulatedLocation:fix];
								if ([(id)simulator respondsToSelector:@selector(flush)]) {
									[simulator flush];
								}
								given = fix;
								last_fed = now;
								fed++;
							}
							if (!active) {
								[simulator startLocationSimulation];
								sessions++;
								said = now;
								say("gnss_feed: forwarding modem fixes, +-%.0f m\n", accuracy);
							}
							active = YES;
							last_fix = now - (uptime_ms - state.updated_ms) / 1000.0;
							last_acc = (float)accuracy;
							best_acc = fminf(best_acc, last_acc);
						}
					}
					if (seed != nil && !seed_started && state.fixes == 0) {
						if (seed_deadline == 0) {
							seed_deadline = now + seed_wait;
						}
						if ([CLLocationManager locationServicesEnabled]) {
							seed_started = YES;
							if (![seed start]) {
								say("gnss_feed: effective seed bundle or manager unavailable\n");
							}
						} else if (now >= seed_deadline) {
							seed_started = YES;
							puts("gnss_feed: Location Services unavailable for the seed");
						}
					}
				} else if (read_ok) {
					reports = 0;
					[seed stopBecause:"LOC session unavailable"];
				}
				if (active && (now - last_fix >= FIX_TIMEOUT || (read_ok && state.state != GNSS_RUNNING))) {
					stop_simulation(simulator);
					active = NO;
					given = nil;
					puts("gnss_feed: modem fixes stopped");
				}
				if (active && now - said >= 60) {
					said = now;
					say("gnss_feed: %u fixes delivered, %u held while stationary, last +-%.0f m, best +-%.0f m\n",
					    fed, held, last_acc, best_acc);
				}
			}
		});
		dispatch_resume(timer);
		dispatch_main();
	}
}
