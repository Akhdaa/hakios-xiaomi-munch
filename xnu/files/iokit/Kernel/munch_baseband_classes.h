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
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLocks.h>

extern "C" bool hakios_munch_alt_modem(void);

class AppleIPAppenderUserClient final : public IOUserClient
{
	OSDeclareDefaultStructors(AppleIPAppenderUserClient);
	IOLock *gate = nullptr;
	bool closed = false;
	bool txHeld = false;
	bool ownsInternetPDP = false;

	void closeGate();

public:
	bool initWithTask(task_t task, void *securityID, UInt32 type, OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose() APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
	IOReturn nativeMethod(uint32_t, IOExternalMethodArguments *);
};

class AppleIPAppender final : public IOService
{
	OSDeclareDefaultStructors(AppleIPAppender);

public:
	IOReturn newUserClient(task_t task, void *securityID, UInt32 type, OSDictionary *properties,
	    LIBKERN_RETURNS_RETAINED IOUserClient **handler) APPLE_KEXT_OVERRIDE;

	IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) APPLE_KEXT_OVERRIDE;
	IOReturn openNative(task_t, void *, UInt32, OSDictionary *, IOUserClient **);
};

/* The stock controller first matches this class and registers for interest.
 * The SDX55 mission worker owns hardware power and reset throughout. */
class AppleBaseband final : public IOService
{
	OSDeclareDefaultStructors(AppleBaseband);

public:
	IOReturn newUserClient(task_t task, void *securityID, UInt32 type, OSDictionary *properties,
	    LIBKERN_RETURNS_RETAINED IOUserClient **handler) APPLE_KEXT_OVERRIDE;

	IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) APPLE_KEXT_OVERRIDE;
	IOReturn openNative(task_t, void *, UInt32, OSDictionary *, IOUserClient **);
	IOReturn setProperties(OSObject *) APPLE_KEXT_OVERRIDE;
};

class AppleBasebandUserClient final : public IOUserClient
{
	OSDeclareDefaultStructors(AppleBasebandUserClient);

public:
	IOReturn clientClose() APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
	IOReturn nativeMethod(uint32_t, IOExternalMethodArguments *);
};
