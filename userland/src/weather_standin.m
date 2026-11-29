/*
 * WeatherDaemon's local v3 adapter follows the protocol documented by
 * dekefake/hackios-op8pro 8ee16d12. The only upstream is Open-Meteo.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <math.h>
#include "gnss_bootargs.h"

static NSString *
condition(NSInteger wmo)
{
	switch (wmo) {
	case 0: return @"Clear";
	case 1: return @"MostlyClear";
	case 2: return @"PartlyCloudy";
	case 3: return @"Cloudy";
	case 45: case 48: return @"Foggy";
	case 51: case 53: case 55: return @"Drizzle";
	case 56: case 57: return @"FreezingDrizzle";
	case 66: case 67: return @"FreezingRain";
	case 65: case 82: return @"HeavyRain";
	case 61: case 63: case 80: case 81: return @"Rain";
	case 71: case 73: case 75: case 77: case 85: case 86: return @"Snow";
	case 95: case 96: case 99: return @"Thunderstorms";
	default: return @"Cloudy";
	}
}

static NSNumber *
sample(NSDictionary *series, NSString *key, NSUInteger i)
{
	id samples = series[key];
	if (![samples isKindOfClass:NSArray.class] || i >= [samples count]) {
		return nil;
	}
	id value = samples[i];
	return [value isKindOfClass:NSNumber.class] && isfinite([value doubleValue]) ? value : nil;
}

static double
value(NSDictionary *series, NSString *key, NSUInteger i)
{
	return [sample(series, key, i) doubleValue];
}

static NSDictionary *
weather_hour(NSDictionary *hour, NSUInteger i, NSString *start)
{
	return @{
		@"forecastStart": start,
		@"conditionCode": condition([sample(hour, @"weather_code", i) integerValue]),
		@"daylight": @((BOOL)(value(hour, @"is_day", i) == 1)),
		@"cloudCover": @(value(hour, @"cloud_cover", i) / 100),
		@"humidity": @(value(hour, @"relative_humidity_2m", i) / 100),
		@"precipitationAmount": @(value(hour, @"precipitation", i)),
		@"precipitationChance": @(value(hour, @"precipitation_probability", i) / 100),
		@"temperature": sample(hour, @"temperature_2m", i),
		@"temperatureApparent": @(value(hour, @"apparent_temperature", i)),
		@"uvIndex": @((NSInteger)lround(value(hour, @"uv_index", i))),
		@"visibility": @(value(hour, @"visibility", i)),
		@"windSpeed": @(value(hour, @"wind_speed_10m", i)),
		@"windDirection": @([sample(hour, @"wind_direction_10m", i) integerValue]),
	};
}

static NSNumber *
recent_sum(NSDictionary *hour, NSString *key, NSUInteger i, NSUInteger count)
{
	double sum = 0;
	for (NSUInteger offset = 0; offset < count && offset <= i; offset++) {
		sum += value(hour, key, i - offset);
	}
	return @(sum);
}

static NSDictionary *
weather_model(NSDictionary *forecast, double lat, double lon)
{
	NSDictionary *hour = forecast[@"hourly"], *daily = forecast[@"daily"];
	if (![hour isKindOfClass:NSDictionary.class] || ![daily isKindOfClass:NSDictionary.class] ||
	    ![hour[@"time"] isKindOfClass:NSArray.class] || ![daily[@"time"] isKindOfClass:NSArray.class]) {
		return nil;
	}
	NSDate *now = [NSDate date];
	NSISO8601DateFormatter *iso = [NSISO8601DateFormatter new];
	NSDictionary *metadata = @{
		@"readTime": [iso stringFromDate:now], @"expireTime": [iso stringFromDate:[now dateByAddingTimeInterval:900]],
		@"latitude": @(lat), @"longitude": @(lon), @"units": @"m", @"version": @1,
		@"providerName": @"Open-Meteo", @"attributionURL": @"https://open-meteo.com/"
	};
	NSArray *hour_times = hour[@"time"];
	NSUInteger first = 0;
	while (first + 1 < hour_times.count && value(hour, @"time", first + 1) <= now.timeIntervalSince1970 &&
	    sample(hour, @"time", first + 1) != nil) {
		first++;
	}
	NSMutableArray *hours = [NSMutableArray array];
	for (NSUInteger i = first; i < hour_times.count && hours.count < 240; i++) {
		NSNumber *time = sample(hour, @"time", i);
		if (time != nil && sample(hour, @"temperature_2m", i) != nil) {
			NSString *start = [iso stringFromDate:[NSDate dateWithTimeIntervalSince1970:time.doubleValue]];
			[hours addObject:weather_hour(hour, i, start)];
		}
	}
	if (hours.count == 0 || sample(hour, @"temperature_2m", first) == nil) {
		return nil;
	}

	NSMutableArray *days = [NSMutableArray array];
	NSArray *day_times = daily[@"time"];
	for (NSUInteger i = 0; i < day_times.count && days.count < 10; i++) {
		NSNumber *time = sample(daily, @"time", i);
		NSNumber *max = sample(daily, @"temperature_2m_max", i), *min = sample(daily, @"temperature_2m_min", i);
		if (time == nil || max == nil || min == nil) {
			continue;
		}
		NSString *start = [iso stringFromDate:[NSDate dateWithTimeIntervalSince1970:time.doubleValue]];
		NSString *code = condition([sample(daily, @"weather_code", i) integerValue]);
		NSNumber *chance = @(value(daily, @"precipitation_probability_max", i) / 100);
		double cloud = 0, humidity = 0;
		unsigned samples = 0;
		double end = value(daily, @"time", i + 1);
		if (end <= time.doubleValue) {
			end = time.doubleValue + 86400;
		}
		for (NSUInteger j = 0; j < hour_times.count; j++) {
			double moment = value(hour, @"time", j);
			if (moment >= time.doubleValue && moment < end && value(hour, @"is_day", j) == 1) {
				cloud += value(hour, @"cloud_cover", j);
				humidity += value(hour, @"relative_humidity_2m", j);
				samples++;
			}
		}
		NSDictionary *dayPart = @{
			@"cloudCover": @(samples != 0 ? cloud / samples / 100 : 0), @"conditionCode": code,
			@"humidity": @(samples != 0 ? humidity / samples / 100 : 0), @"precipitationChance": chance,
			@"windSpeed": @(value(daily, @"wind_speed_10m_max", i))
		};
		[days addObject:@{
			@"forecastStart": start, @"temperatureMax": max, @"temperatureMin": min, @"conditionCode": code,
			@"maxUvIndex": @((NSInteger)lround(value(daily, @"uv_index_max", i))),
			@"precipitationAmount": @(value(daily, @"precipitation_sum", i)), @"precipitationChance": chance,
			@"snowfallAmount": @(value(daily, @"snowfall_sum", i) * 10), @"daytimeForecast": dayPart
		}];
	}
	if (days.count == 0) {
		return nil;
	}
	NSMutableDictionary *current = [hours[0] mutableCopy];
	current[@"metadata"] = metadata;
	current[@"asOf"] = current[@"forecastStart"];
	[current removeObjectsForKeys:@[@"forecastStart", @"precipitationAmount", @"precipitationChance"]];
	current[@"precipitationIntensity"] = @(value(hour, @"precipitation", first));
	for (NSNumber *window in @[@1, @6, @24]) {
		NSString *period = [NSString stringWithFormat:@"%@h", window];
		NSUInteger count = window.unsignedIntegerValue;
		current[[@"precipitationAmount" stringByAppendingString:period]] = recent_sum(hour, @"precipitation", first, count);
		current[[@"snowfallAmount" stringByAppendingString:period]] = @([recent_sum(hour, @"snowfall", first, count) doubleValue] * 10);
	}
	current[@"temperatureTodayMax"] = days[0][@"temperatureMax"];
	current[@"temperatureTodayMin"] = days[0][@"temperatureMin"];
	NSString *date = [iso stringFromDate:now];
	NSString *precipitation = value(hour, @"snowfall", first) > 0 ? @"snow" :
	    value(hour, @"precipitation", first) > 0 ? @"rain" : @"clear";
	return @{
		@"currentWeather": current,
		@"forecastHourly": @{@"metadata": metadata, @"hours": hours},
		@"forecastDaily": @{@"metadata": metadata, @"days": days},
		@"severeWeather": @{@"metadata": metadata, @"events": @[]},
		@"weatherAlerts": @{@"metadata": metadata, @"alerts": @[]},
		@"weatherChange": @{@"metadata": metadata, @"changes": @[]},
		@"airQuality": @{@"metadata": metadata},
		@"appLocationConfig": @{@"metadata": metadata},
		@"forecastNextHour": @{@"metadata": metadata, @"condition": @[], @"minutes": @[],
		    @"summary": @{@"startTime": date, @"endTime": [iso stringFromDate:[now dateByAddingTimeInterval:3600]],
		                  @"condition": precipitation}},
	};
}

static NSString *const local_signature = @"hakios-weather-local";

static BOOL
weather_host(NSString *host)
{
	return [host isEqualToString:@"weatherkit.apple.com"] || [host isEqualToString:@"weather-data.apple.com"] ||
	       [host isEqualToString:@"weather-map2.apple.com"];
}

static BOOL
coordinates(NSURL *url, double *lat, double *lon)
{
	NSArray<NSString *> *parts = url.path.pathComponents;
	if (parts.count != 6 || ![parts[1] isEqualToString:@"v3"] || ![parts[2] isEqualToString:@"weather"]) {
		return NO;
	}
	char *end;
	const char *a = parts[4].UTF8String, *b = parts[5].UTF8String;
	*lat = strtod(a, &end);
	if (end == a || *end != '\0' || !isfinite(*lat) || fabs(*lat) > 90) {
		return NO;
	}
	*lon = strtod(b, &end);
	return end != b && *end == '\0' && isfinite(*lon) && fabs(*lon) <= 180;
}

static NSURL *
forecast_url(double lat, double lon)
{
	NSString *request = [NSString stringWithFormat:
	    @"https://api.open-meteo.com/v1/forecast?latitude=%.2f&longitude=%.2f"
	     "&timeformat=unixtime&timezone=auto&past_hours=24&forecast_days=10"
	     "&hourly=temperature_2m,relative_humidity_2m,apparent_temperature,precipitation,precipitation_probability,"
	     "snowfall,weather_code,cloud_cover,visibility,wind_speed_10m,wind_direction_10m,uv_index,is_day"
	     "&daily=temperature_2m_max,temperature_2m_min,weather_code,uv_index_max,precipitation_sum,"
	     "precipitation_probability_max,snowfall_sum,wind_speed_10m_max", lat, lon];
	return [NSURL URLWithString:request];
}

static NSString *
base64url(NSData *data)
{
	NSString *base = [data base64EncodedStringWithOptions:0];
	base = [base stringByReplacingOccurrencesOfString:@"+" withString:@"-"];
	base = [base stringByReplacingOccurrencesOfString:@"/" withString:@"_"];
	return [base stringByReplacingOccurrencesOfString:@"=" withString:@""];
}

static NSDictionary *
local_token(void)
{
	/* This placeholder is served and consumed locally inside the Weather processes. */
	NSNumber *expiry = @((uint64_t)[NSDate dateWithTimeIntervalSinceNow:3600].timeIntervalSince1970);
	NSData *claims = [NSJSONSerialization dataWithJSONObject:@{@"exp": expiry} options:0 error:NULL];
	NSString *token = [NSString stringWithFormat:@"eyJhbGciOiJub25lIn0.%@.%@", base64url(claims),
	    base64url([local_signature dataUsingEncoding:NSUTF8StringEncoding])];
	return @{@"token": token, @"access_token": token, @"expires_in": @3600};
}

@interface HKWeatherProtocol : NSURLProtocol <NSURLSessionTaskDelegate>
@property(nonatomic) NSURLSession *upstream;
@property(nonatomic) NSURLSessionDataTask *task;
@property(nonatomic) BOOL stopped;
@end

@implementation HKWeatherProtocol

+ (BOOL)canInitWithRequest:(NSURLRequest *)request
{
	return weather_host(request.URL.host.lowercaseString) ||
	       [[request valueForHTTPHeaderField:@"Authorization"]
	           hasSuffix:[@"." stringByAppendingString:base64url([local_signature dataUsingEncoding:NSUTF8StringEncoding])]];
}

+ (NSURLRequest *)canonicalRequestForRequest:(NSURLRequest *)request
{
	return request;
}

- (void)reply:(NSDictionary *)object status:(NSInteger)status
{
	@synchronized (self) {
		if (self.stopped) {
			return;
		}
		NSData *data = [NSJSONSerialization dataWithJSONObject:object options:0 error:NULL];
		NSHTTPURLResponse *response = [[NSHTTPURLResponse alloc] initWithURL:self.request.URL statusCode:status HTTPVersion:@"HTTP/1.1"
		    headerFields:@{@"Content-Type": @"application/json", @"Cache-Control": @"no-store"}];
		[self.client URLProtocol:self didReceiveResponse:response cacheStoragePolicy:NSURLCacheStorageNotAllowed];
		if (!self.stopped && data != nil) {
			[self.client URLProtocol:self didLoadData:data];
		}
		if (!self.stopped) {
			[self.client URLProtocolDidFinishLoading:self];
		}
	}
}

- (void)startLoading
{
	NSURL *url = self.request.URL;
	double lat, lon;

	if (weather_host(url.host.lowercaseString) && [url.path isEqualToString:@"/v3/token"]) {
		[self reply:local_token() status:200];
	} else if (weather_host(url.host.lowercaseString) && [url.path hasPrefix:@"/v3/availability/"]) {
		[self reply:@{@"availability": @[@"currentWeather", @"forecastDaily", @"forecastHourly"]} status:200];
	} else if (weather_host(url.host.lowercaseString) && coordinates(url, &lat, &lon)) {
		NSURLSessionConfiguration *config = NSURLSessionConfiguration.ephemeralSessionConfiguration;
		config.timeoutIntervalForRequest = 15;
		config.timeoutIntervalForResource = 20;
		config.HTTPShouldSetCookies = NO;
		config.HTTPCookieStorage = nil;
		config.URLCredentialStorage = nil;
		config.URLCache = nil;
		@synchronized (self) {
			if (self.stopped) {
				return;
			}
			self.upstream = [NSURLSession sessionWithConfiguration:config delegate:self delegateQueue:nil];
			self.task = [self.upstream dataTaskWithURL:forecast_url(lat, lon)
			    completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
				NSDictionary *model = nil;
				if (error == nil && [(NSHTTPURLResponse *)response statusCode] == 200 && data.length <= 512 * 1024) {
					id json = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
					if ([json isKindOfClass:NSDictionary.class]) {
						model = weather_model(json, lat, lon);
					}
				}
				[self reply:model ?: @{} status:model != nil ? 200 : 502];
				@synchronized (self) {
					[self.upstream finishTasksAndInvalidate];
					self.upstream = nil;
					self.task = nil;
				}
			}];
			[self.task resume];
		}
	} else {
		[self reply:@{} status:404];
	}
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request
    completionHandler:(void (^)(NSURLRequest *))completion
{
	(void)session;
	(void)task;
	(void)response;
	(void)request;
	completion(nil);
}

- (void)stopLoading
{
	@synchronized (self) {
		self.stopped = YES;
		[self.task cancel];
		[self.upstream invalidateAndCancel];
		self.task = nil;
		self.upstream = nil;
	}
}

@end

static NSURLSessionConfiguration *
configured(NSURLSessionConfiguration *config)
{
	NSURLSessionConfiguration *copy = [config copy];
	NSArray *classes = copy.protocolClasses ?: @[];
	if (![classes containsObject:HKWeatherProtocol.class]) {
		copy.protocolClasses = [@[HKWeatherProtocol.class] arrayByAddingObjectsFromArray:classes];
	}
	return copy;
}

static NSURLSession *(*session_create)(id, SEL, NSURLSessionConfiguration *);
static NSURLSession *(*session_create_delegate)(id, SEL, NSURLSessionConfiguration *, id, NSOperationQueue *);
static id (*mescal_sign)(id, SEL, NSData *, NSInteger, id, NSError **);

static NSURLSession *
session_hook(id cls, SEL sel, NSURLSessionConfiguration *config)
{
	return session_create(cls, sel, configured(config));
}

static NSURLSession *
session_delegate_hook(id cls, SEL sel, NSURLSessionConfiguration *config, id delegate, NSOperationQueue *queue)
{
	return session_create_delegate(cls, sel, configured(config), delegate, queue);
}

static id
mescal_hook(id cls, SEL sel, NSData *payload, NSInteger type, id bag, NSError **error)
{
	Dl_info caller;
	if (type == 1 && dladdr(__builtin_return_address(0), &caller) && caller.dli_fname != NULL &&
	    strstr(caller.dli_fname, "/WeatherDaemon.framework/") != NULL) {
		return [local_signature dataUsingEncoding:NSUTF8StringEncoding];
	}
	return mescal_sign(cls, sel, payload, type, bag, error);
}

__attribute__((constructor))
static void
weather_init(void)
{
	@autoreleasepool {
		char args[4096] = "";
		size_t size = sizeof(args) - 1;
		NSString *bundle = NSBundle.mainBundle.bundleIdentifier;
		if ((![bundle isEqualToString:@"com.apple.weather"] && ![bundle isEqualToString:@"com.apple.weather.widget"]) ||
		    sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || boot_arg_number(args, "weather_standin=") != 1) {
			return;
		}
		[NSURLProtocol registerClass:HKWeatherProtocol.class];
		Method create = class_getClassMethod(NSURLSession.class, @selector(sessionWithConfiguration:));
		Method with_delegate = class_getClassMethod(NSURLSession.class, @selector(sessionWithConfiguration:delegate:delegateQueue:));
		if (create != NULL) {
			session_create = (void *)method_setImplementation(create, (IMP)session_hook);
		}
		if (with_delegate != NULL) {
			session_create_delegate = (void *)method_setImplementation(with_delegate, (IMP)session_delegate_hook);
		}
		(void)dlopen("/System/Library/PrivateFrameworks/AppleMediaServices.framework/AppleMediaServices", RTLD_LAZY | RTLD_LOCAL);
		Method sign = class_getClassMethod(NSClassFromString(@"AMSMescal"), NSSelectorFromString(@"signatureFromData:type:bag:error:"));
		if (sign != NULL) {
			mescal_sign = (void *)method_setImplementation(sign, (IMP)mescal_hook);
		}
	}
}
