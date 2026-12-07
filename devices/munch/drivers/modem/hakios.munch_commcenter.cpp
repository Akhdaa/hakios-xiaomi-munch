/*
 * Ported from printlndarling/hakios-thyme f5561db8bb58df6254cf0570761bdfd64f24319e.
 * SPDX-License-Identifier: MIT
 * Adapted from JopangJovan/hackios-xnu-kernel-umi, hakios.umi_commcenter.cpp.
 *
 * Copyright (c) 2025-2026 the HakiOS authors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
/* iOS 16.5 IOKit compatibility for Munch's SDX55 mission session. */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSBoolean.h>

#include "../../bsd/sys/hakios.munch_commcenter.h"

extern "C" const uint8_t *hakios_munch_x55_image_read(const char *, const char *, uint64_t *, int *, unsigned, bool *);
extern "C" void hakios_tl(const char *, ...) __printflike(1, 2);

enum : uint32_t {
	kReportLinkThroughput = 11,
	kBlockPDPTraffic = 16,
	kBasebandGetReset = 3,
	kBasebandPowerCycle = 6,
	kBasebandIdentifyClient = 15,
	kBasebandSetManagerState = 22,
	kBasebandGetManagerState = 23,
	kBasebandClearFrequencyList = 32,
	/* HakiOS only: a trace line from the munch CommCenter library, whose
	 * sandbox has no /dev/console. Not an Apple selector. */
	kBasebandHakiosTrace = 0x484b,
	/* pdp_ip0 maps to the SDX55 Internet bearer on en1. */
	kInternetPDP = 0,
};

static_assert(sizeof(munch_pdp_throughput) == 32, "20F66 throughput wire layout");

#include "munch_baseband_classes.h"

OSDefineMetaClassAndStructors(AppleIPAppenderUserClient, IOUserClient)
OSDefineMetaClassAndStructors(AppleIPAppender, IOService)
OSDefineMetaClassAndStructors(AppleBaseband, IOService)
OSDefineMetaClassAndStructors(AppleBasebandUserClient, IOUserClient)

enum : unsigned {
	kSDX55Online = 1u << 0,
	kAppleManagerStarted = 1u << 1,
};
static unsigned basebandState;

bool
AppleIPAppenderUserClient::initWithTask(task_t task, void *securityID, UInt32 type, OSDictionary *properties)
{
	if (!IOUserClient::initWithTask(task, securityID, type, properties)) {
		return false;
	}
	/* Stock CommCenter has no binding to Munch's WDS session yet. The
	 * entitled RAM integration probe exercises the confirmed mapping. */
	auto entitlement = IOUserClient::copyClientEntitlement(task, "com.hakios.sdx55-pdp-control");
	ownsInternetPDP = entitlement == kOSBooleanTrue;
	OSSafeReleaseNULL(entitlement);
	return true;
}

bool
AppleIPAppenderUserClient::start(IOService *provider)
{
	gate = IOLockAlloc();
	return gate && IOUserClient::start(provider);
}

void
AppleIPAppenderUserClient::closeGate()
{
	IOLockLock(gate);
	closed = true;
	if (txHeld) {
		munch_commcenter_hold_tx(false);
		txHeld = false;
	}
	IOLockUnlock(gate);
}

IOReturn
AppleIPAppenderUserClient::clientClose()
{
	closeGate();
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
AppleIPAppenderUserClient::free()
{
	if (gate) {
		closeGate();
		IOLockFree(gate);
	}
	IOUserClient::free();
}

IOReturn
AppleIPAppenderUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	if (hakios_munch_alt_modem()) {
		return nativeMethod(selector, args);
	}
	if (selector != kReportLinkThroughput && selector != kBlockPDPTraffic) {
		return kIOReturnUnsupported;
	}
	if (!args || args->asyncWakePort != MACH_PORT_NULL ||
	    args->scalarOutputCount || args->structureOutputSize || args->structureOutputDescriptor) {
		return kIOReturnBadArgument;
	}
	if (selector == kReportLinkThroughput) {
		if (args->scalarInputCount || !args->structureInput || args->structureInputDescriptor ||
		    args->structureInputSize != sizeof(munch_pdp_throughput)) {
			return kIOReturnBadArgument;
		}
		munch_pdp_throughput rates;
		memcpy(&rates, args->structureInput, sizeof(rates));
		IOLockLock(gate);
		if (closed) {
			IOLockUnlock(gate);
			return kIOReturnNotOpen;
		}
		int error = munch_commcenter_report_throughput(&rates);
		IOLockUnlock(gate);
		static unsigned throughputLogs;
		if (__atomic_fetch_add(&throughputLogs, 1, __ATOMIC_RELAXED) < 12) {
			hakios_tl("Munch CommCenter: en1 throughput errno=%d\n", error);
		}
		return error ? kIOReturnNotReady : kIOReturnSuccess;
	}
	if (args->scalarInputCount != 2 || !args->scalarInput ||
	    args->structureInputSize || args->structureInputDescriptor || args->scalarInput[1] > 1) {
		return kIOReturnBadArgument;
	}
	if (args->scalarInput[0] != kInternetPDP) {
		static unsigned unsupportedLogs;
		if (__atomic_fetch_add(&unsupportedLogs, 1, __ATOMIC_RELAXED) < 12) {
			hakios_tl("Munch CommCenter: unsupported PDP context %llu\n", args->scalarInput[0]);
		}
		return kIOReturnUnsupported;
	}
	if (!ownsInternetPDP) {
		static unsigned unboundLogs;
		if (__atomic_fetch_add(&unboundLogs, 1, __ATOMIC_RELAXED) < 12) {
			hakios_tl("Munch CommCenter: PDP request has no SDX55 bearer binding\n");
		}
		return kIOReturnNotReady;
	}
	bool hold = args->scalarInput[1] != 0;
	IOLockLock(gate);
	bool applied = !closed;
	if (applied && txHeld != hold) {
		munch_commcenter_hold_tx(hold);
		txHeld = hold;
	}
	IOLockUnlock(gate);
	static unsigned pdpLogs;
	if (__atomic_fetch_add(&pdpLogs, 1, __ATOMIC_RELAXED) < 24) {
		hakios_tl("Munch CommCenter: Internet PDP TX hold=%u applied=%u\n", hold, applied);
	}
	return applied ? kIOReturnSuccess : kIOReturnNotOpen;
}

template <class Client>
static IOReturn
openClient(IOService *provider, task_t task, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler, const char *access)
{
	if (type || !handler) {
		return kIOReturnBadArgument;
	}
	*handler = nullptr;
	auto entitlement = IOUserClient::copyClientEntitlement(task, access);
	bool entitled = entitlement == kOSBooleanTrue;
	OSSafeReleaseNULL(entitlement);
	if (!entitled) {
		return kIOReturnNotPrivileged;
	}
	auto *client = OSTypeAlloc(Client);
	if (!client) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(task, securityID, type, properties) || !client->attach(provider)) {
		client->release();
		return kIOReturnNoResources;
	}
	if (!client->start(provider)) {
		client->detach(provider);
		client->release();
		return kIOReturnError;
	}
	*handler = client;
	return kIOReturnSuccess;
}

IOReturn
AppleIPAppender::newUserClient(task_t task, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	if (hakios_munch_alt_modem()) {
		return openNative(task, securityID, type, properties, handler);
	}
	return openClient<AppleIPAppenderUserClient>(this, task, securityID, type, properties,
	    handler, "com.apple.driver.AppleIPAppender.user-access");
}

IOReturn
AppleBaseband::newUserClient(task_t task, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	if (hakios_munch_alt_modem()) {
		return openNative(task, securityID, type, properties, handler);
	}
	IOReturn result = openClient<AppleBasebandUserClient>(this, task, securityID, type, properties,
	    handler, "com.apple.driver.AppleBasebandPCI.user-access");
	hakios_tl("Munch CommCenter: AppleBaseband open type=%u result=%#x\n", type, result);
	return result;
}

IOReturn
AppleBasebandUserClient::clientClose()
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn
AppleBasebandUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	if (hakios_munch_alt_modem()) {
		return nativeMethod(selector, args);
	}
	unsigned state = __atomic_load_n(&basebandState, __ATOMIC_ACQUIRE);
	/* Thyme's coachz_bb_control.h traces these to TelephonyBaseband. The
	 * externally booted X55 has no Apple coexistence frequency list or
	 * board power control. Acknowledge the host request in mission mode. */
	if (selector == kBasebandClearFrequencyList || selector == kBasebandPowerCycle) {
		const unsigned inputs = selector == kBasebandClearFrequencyList ? 1 : 0;
		if (!args || args->asyncWakePort != MACH_PORT_NULL ||
		    args->scalarInputCount != inputs || (inputs && !args->scalarInput) ||
		    args->scalarOutputCount || args->structureInputSize || args->structureInputDescriptor ||
		    args->structureOutputSize || args->structureOutputDescriptor) {
			return kIOReturnBadArgument;
		}
		if (!(state & kSDX55Online) || isInactive()) return kIOReturnNotReady;
		static unsigned acknowledgements;
		if (__atomic_fetch_add(&acknowledgements, 1, __ATOMIC_RELAXED) < 12) {
			hakios_tl("Munch CommCenter: AppleBaseband selector=%u acknowledged in mission mode\n", selector);
		}
		return kIOReturnSuccess;
	}
	if (selector == kBasebandGetReset || selector == kBasebandGetManagerState ||
	    selector == kBasebandSetManagerState) {
		if (!args || args->asyncWakePort != MACH_PORT_NULL || args->structureInputSize ||
		    args->structureInputDescriptor || args->structureOutputSize || args->structureOutputDescriptor) {
			return kIOReturnBadArgument;
		}
		if (selector == kBasebandSetManagerState) {
			if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount ||
			    args->scalarInput[0] > 1) {
				return kIOReturnBadArgument;
			}
			/* ABM's manager lifetime is independent of modem power. */
			unsigned requested = kSDX55Online | (args->scalarInput[0] ? kAppleManagerStarted : 0);
			while ((state & kSDX55Online) && !isInactive()) {
				if (__atomic_compare_exchange_n(&basebandState, &state, requested, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					return kIOReturnSuccess;
				}
			}
			return kIOReturnNotReady;
		}
		if (args->scalarInputCount || args->scalarOutputCount != 1 || !args->scalarOutput) {
			return kIOReturnBadArgument;
		}
		if (!(state & kSDX55Online) || isInactive()) {
			return kIOReturnNotReady;
		}
		args->scalarOutput[0] = selector == kBasebandGetManagerState && (state & kAppleManagerStarted);
		static unsigned statusLogs;
		if (__atomic_fetch_add(&statusLogs, 1, __ATOMIC_RELAXED) < 12) {
			hakios_tl("Munch CommCenter: AppleBaseband status selector=%u value=%llu\n",
			    selector, args->scalarOutput[0]);
		}
		return kIOReturnSuccess;
	}
	if (selector == kBasebandHakiosTrace) {
		/* Printable text only; runs of six or more digits are masked so an
		 * identity can never reach the log. */
		if (!args || args->asyncWakePort != MACH_PORT_NULL || args->scalarInputCount ||
		    args->scalarOutputCount || args->structureOutputSize || args->structureOutputDescriptor ||
		    !args->structureInput || args->structureInputDescriptor ||
		    args->structureInputSize == 0 || args->structureInputSize > 200) {
			return kIOReturnBadArgument;
		}
		static unsigned traceLines;
		if (__atomic_fetch_add(&traceLines, 1, __ATOMIC_RELAXED) >= 400) return kIOReturnSuccess;
		const char *in = static_cast<const char *>(args->structureInput);
		char line[204];
		size_t n = 0;
		for (size_t i = 0; i < args->structureInputSize && in[i]; i++) {
			char c = in[i];
			line[n++] = (c >= 0x20 && c < 0x7f) ? c : ' ';
		}
		line[n] = '\0';
		for (size_t i = 0; i < n;) {
			size_t j = i;
			while (j < n && line[j] >= '0' && line[j] <= '9') j++;
			if (j - i >= 6) memset(line + i, '#', j - i);
			i = j > i ? j : i + 1;
		}
		hakios_tl("Munch CC lib: %s\n", line);
		return kIOReturnSuccess;
	}
	if (selector != kBasebandIdentifyClient) {
		static unsigned unsupportedLogs;
		if (__atomic_fetch_add(&unsupportedLogs, 1, __ATOMIC_RELAXED) < 24 && args) {
			hakios_tl("Munch CommCenter: AppleBaseband selector=%u in=%u/%u out=%u/%u unsupported\n",
			    selector, args->scalarInputCount, args->structureInputSize,
			    args->scalarOutputCount, args->structureOutputSize);
		}
		return kIOReturnUnsupported;
	}
	/* TelephonyBaseband formats its client label into a fixed 64-byte buffer. */
	constexpr size_t labelSize = 64;
	if (!args || args->asyncWakePort != MACH_PORT_NULL || args->scalarInputCount ||
	    args->scalarOutputCount || args->structureOutputSize || args->structureOutputDescriptor ||
	    !args->structureInput || args->structureInputDescriptor || args->structureInputSize != labelSize) {
		return kIOReturnBadArgument;
	}
	const char *label = static_cast<const char *>(args->structureInput);
	if (!label[0] || !memchr(label, '\0', labelSize)) {
		return kIOReturnBadArgument;
	}
	if (!setProperty("ClientName", label)) {
		return kIOReturnNoMemory;
	}
	hakios_tl("Munch CommCenter: AppleBaseband client identified\n");
	return kIOReturnSuccess;
}

static IOService *appender;
static IOService *baseband;

static IOService *
attachService(IOService *service, IOService *provider)
{
	if (!service) {
		return nullptr;
	}
	if (service->init() && service->attach(provider)) {
		if (service->start(provider)) {
			return service;
		}
		service->detach(provider);
	}
	service->release();
	return nullptr;
}

bool
munch_commcenter_configured()
{
	uint64_t length = 0;
	const uint8_t *enabled = hakios_munch_x55_image_read("etc", "munch-commcenter", &length, nullptr, 2000, nullptr);
	return enabled && length == 2 && enabled[0] == '1' && enabled[1] == '\n';
}

bool
munch_commcenter_start()
{
	/* The mission thread checks the RAM image marker before entering service. */
	IOService *provider = IOService::getServiceRoot();
	if (!provider) {
		return false;
	}
	appender = attachService(OSTypeAlloc(AppleIPAppender), provider);
	baseband = attachService(OSTypeAlloc(AppleBaseband), provider);
	/* TelephonyBaseband treats bootstage >= 2 as an awake modem. DMS has
	 * already confirmed the SDX55 mission session before publication. */
	if (!appender || !baseband || !baseband->setProperty("bootstage", 2, 32) ||
	    !baseband->setProperty("MunchExternallyBooted", kOSBooleanTrue)) {
		munch_commcenter_stop();
		hakios_tl("Munch CommCenter: could not publish compatibility services\n");
		return false;
	}
	appender->registerService(kIOServiceSynchronous);
	__atomic_store_n(&basebandState, kSDX55Online, __ATOMIC_RELEASE);
	baseband->registerService(kIOServiceSynchronous);
	hakios_tl("Munch CommCenter: IPAppender and live SDX55 baseband published\n");
	return true;
}

void
munch_commcenter_stop()
{
	__atomic_store_n(&basebandState, 0u, __ATOMIC_RELEASE);
	if (baseband) {
		baseband->removeProperty("MunchExternallyBooted");
		baseband->setProperty("bootstage", uint64_t{0}, 32);
		baseband->terminate(kIOServiceRequired);
		OSSafeReleaseNULL(baseband);
	}
	if (appender) {
		appender->terminate(kIOServiceRequired);
		OSSafeReleaseNULL(appender);
	}
}
