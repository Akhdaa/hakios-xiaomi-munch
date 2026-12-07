/* Software system bag for a single RAM boot.
 * JopangJovan/hackios-xnu-kernel-umi 0afc2bf, b0d0d9f, bde76c3
 */
#ifndef HAKIOS_PASSCODE_SYSTEM_H
#define HAKIOS_PASSCODE_SYSTEM_H

#include "PasscodeClient.h"

enum : uint32_t {
    kAKSCreate = 2,
    kAKSSave = 3,
    kAKSUnload = 4,
    kAKSInstallSystem = 5,
    kAKSLoad = 6,
    kAKSLockBag = 0x0d,
    kAKSChangeSecret = 0x0f,
    kAKSVerifySecret = 0x69,
    kAKSStartFresh = 0x7c,
    kAKSStartFreshMagic = 0x484b414b,
    kAKSStateEvent = 0xe3ffd00d,
    kAKSFirstUnlockEvent = 0xe3ffd00f,
};

static struct {
    IOLock *lock;
    bool awaitingLoad, installed, firstEventSent;
    uint64_t generation;
    PasscodeBag bag;
} gSystemBag;

static uint8_t
aks_system_flags()
{
    if (gSystemBag.awaitingLoad) return 1;
    if (!gSystemBag.installed) return kAKSStateFlags;
    return aks_flags(&gSystemBag.bag);
}

static IOReturn
aks_start_fresh()
{
    if (!gSystemBag.awaitingLoad) return kIOReturnBusy;

    /* Seed the A/C keys before securityd starts, and keep this identity when
     * Settings installs the first passcode. No on-disk bootstrap key exists. */
    uint8_t master[32];
    aks_random(master, sizeof(master));
    aks_random(gSystemBag.bag.blob + 48, 16);
    aks_authenticated(&gSystemBag.bag, master);
    aks_wipe(master, sizeof(master));
    gSystemBag.awaitingLoad = false;
    IOLog("MiniAppleKeyStore: fresh RAM session; passcode disappears on reboot\n");
    return kIOReturnSuccess;
}

static IOReturn
aks_stage_candidate(PasscodeClient *client, const uint64_t *in, uint64_t *out)
{
    if (gSystemBag.awaitingLoad) return kIOReturnNotReady;
    PasscodeBag *candidate = NULL;
    for (auto &entry : client->bags) {
        if (!entry.handle) {
            candidate = &entry;
            break;
        }
    }
    if (!candidate || client->sequence >= 0xfffe) return kIOReturnNoResources;

    PasscodeBag *bag = &gSystemBag.bag;
    uint8_t oldSecret[AKS_MAX_SECRET] = {}, newSecret[AKS_MAX_SECRET] = {}, master[32] = {};
    IOReturn ret = aks_secret(in[5], in[6], newSecret);
    if (ret == kIOReturnSuccess && gSystemBag.installed) {
        ret = aks_secret(in[3], in[4], oldSecret);
        if (ret == kIOReturnSuccess && aks_open_bag(bag->blob, AKS_BAG_SIZE, oldSecret, in[4], master)) {
            ret = kIOReturnNotPermitted;
        }
    } else if (ret == kIOReturnSuccess) {
        if (in[3] || in[4]) ret = kIOReturnNotPermitted;
        else memcpy(master, bag->master, sizeof(master));
    }
    if (ret == kIOReturnSuccess) {
        if (aks_seal_bag(newSecret, in[6], bag->blob + 48, master, candidate->blob)) {
            ret = kIOReturnError;
        } else {
            candidate->handle = 0x484c0000 | ++client->sequence;
            candidate->generation = gSystemBag.generation;
            candidate->staged = true;
            /* Only the encrypted envelope is needed for save and install. */
            *out = candidate->handle;
            IOLog("MiniAppleKeyStore: staged passcode candidate\n");
        }
    }
    aks_wipe(oldSecret, sizeof(oldSecret));
    aks_wipe(newSecret, sizeof(newSecret));
    aks_wipe(master, sizeof(master));
    return ret;
}

static IOReturn
aks_install_candidate(PasscodeBag *candidate, uint64_t pointer, uint64_t length)
{
    if (candidate->staged) {
        if (gSystemBag.awaitingLoad || candidate->generation != gSystemBag.generation) return kIOReturnBusy;
        if (!length) return kIOReturnBadArgument;
    } else if (!gSystemBag.awaitingLoad || !candidate->loaded || pointer || length) {
        return kIOReturnNotPermitted;
    }

    uint8_t secret[AKS_MAX_SECRET] = {}, master[32] = {};
    IOReturn ret = kIOReturnSuccess;
    if (length) {
        ret = aks_secret(pointer, length, secret);
        if (ret == kIOReturnSuccess && aks_open_bag(candidate->blob, AKS_BAG_SIZE, secret, length, master)) {
            ret = kIOReturnNotPermitted;
        }
    }
    if (ret == kIOReturnSuccess) {
        aks_wipe(&gSystemBag.bag, sizeof(gSystemBag.bag));
        memcpy(gSystemBag.bag.blob, candidate->blob, AKS_BAG_SIZE);
        if (length) aks_authenticated(&gSystemBag.bag, master);
        gSystemBag.awaitingLoad = false;
        gSystemBag.installed = true;
        ++gSystemBag.generation;
        IOLog("MiniAppleKeyStore: installed RAM system bag; locked=%d\n", !length);
    }
    aks_wipe(secret, sizeof(secret));
    aks_wipe(master, sizeof(master));
    return ret;
}

static IOReturn
aks_authenticate_system(uint64_t pointer, uint64_t length, bool verifyOnly)
{
    if (gSystemBag.awaitingLoad) return kIOReturnNotReady;
    if (!gSystemBag.installed) {
        return !verifyOnly && !pointer && !length ? kIOReturnSuccess : kIOReturnNotPermitted;
    }
    PasscodeBag *bag = &gSystemBag.bag;
    uint8_t secret[AKS_MAX_SECRET] = {}, master[32] = {};
    IOReturn ret = aks_secret(pointer, length, secret);
    if (ret == kIOReturnSuccess) {
        if (aks_open_bag(bag->blob, AKS_BAG_SIZE, secret, length, master)) {
            ret = kIOReturnNotPermitted;
            if (!verifyOnly) IOLog("MiniAppleKeyStore: system unlock rejected\n");
        } else if (!verifyOnly) {
            aks_authenticated(bag, master);
        }
    }
    aks_wipe(secret, sizeof(secret));
    aks_wipe(master, sizeof(master));
    return ret;
}

/* securityd reserves eight bytes of AES-KW overhead. A uses the live master.
 * Only the independent C key survives relock. Both are absent before a load. */
static IOReturn
aks_system_wrap(uint32_t selector, IOExternalMethodArguments *args)
{
    const bool wrap = selector == kAKSWrapKey;
    if (args->scalarInputCount != 2 || !args->structureInput ||
        (wrap && (!args->scalarOutput || args->scalarOutputCount != 1)) ||
        (!wrap && args->scalarOutputCount)) return kIOReturnBadArgument;
    uint64_t protection = args->scalarInput[1];
    if (protection != 6 && protection != 7) return kIOReturnUnsupported;
    PasscodeBag *bag = &gSystemBag.bag;
    if (protection == 6 ? !bag->unlocked : !bag->everUnlocked) return kIOReturnNotPrivileged;

    size_t length = args->structureInputSize;
    if ((wrap && (length < 16 || length > 64)) ||
        (!wrap && (length < 24 || length > 72)) || length % 8) return kIOReturnBadArgument;
    const auto *input = static_cast<const uint8_t *>(args->structureInput);
    if (!wrap && !memcmp(input, "HKwr", 4)) return kIOReturnNotReady;

    uint8_t classKey[32], key[32], result[72];
    static const uint8_t domain[] = "HakiOS native SecItem AES-KW v1";
    if (protection == 6) aks_class_key(bag->master, bag->blob + 48, 6, classKey);
    else memcpy(classKey, bag->classC, sizeof(classKey));
    aks_hmac(classKey, sizeof(classKey), domain, sizeof(domain) - 1, key);
    int failed = wrap ? aks_wrap(key, input, length, result) : aks_unwrap(key, input, length, result);
    IOReturn ret = failed ? (wrap ? kIOReturnError : kIOReturnBadArgument) :
        aks_answer(args, result, wrap ? length + 8 : length - 8);
    if (ret == kIOReturnSuccess && wrap) args->scalarOutput[0] = protection;
    aks_wipe(classKey, sizeof(classKey));
    aks_wipe(key, sizeof(key));
    aks_wipe(result, sizeof(result));
    return ret;
}

/* The client lock is held. The caller publishes events after releasing both
 * locks so that MobileKeyBag listeners can query back into the service. */
static IOReturn
aks_system_method(PasscodeClient *client, uint32_t selector,
    IOExternalMethodArguments *args, bool admin, bool deviceEntitled)
{
    const uint64_t *in = args->scalarInput;
    uint64_t *out = args->scalarOutput;
    const uint32_t scalars = args->scalarInputCount;
    const bool inputBytes = args->structureInputSize || args->structureInputDescriptor;
    if (scalars && !in) return kIOReturnBadArgument;
    if (current_task() != client->owner) return kIOReturnNotPrivileged;

    const bool state = selector == kAKSGetLockState || selector == kAKSGetDeviceState ||
        selector == kAKSGetExtendedState || selector == kAKSGetBagUUID || selector == kAKSGetSystem;
    const bool device = selector == kAKSLockDevice || selector == kAKSLockDeviceNow || selector == kAKSUnlockDevice;
    const bool classKey = (selector == kAKSWrapKey || selector == kAKSUnwrapKey) && scalars && !in[0];
    if (!admin && !state && !classKey && !(deviceEntitled && scalars && !in[0] && device)) {
        return kIOReturnNotPrivileged;
    }
    if (selector == kAKSStartFresh) {
        if (scalars != 1 || in[0] != kAKSStartFreshMagic || inputBytes || args->scalarOutputCount ||
            args->structureOutputSize || args->structureOutputDescriptor) return kIOReturnBadArgument;
        return aks_start_fresh();
    }
    if (selector == kAKSGetSystem) {
        if (scalars > 1 || (scalars && in[0]) || inputBytes || !out ||
            args->scalarOutputCount != 1) return kIOReturnBadArgument;
        /* keybagd --init enters its load path on NotFound, not NotReady. */
        if (gSystemBag.awaitingLoad) return kIOReturnNotFound;
        out[0] = 0;
        return kIOReturnSuccess;
    }
    if (selector == kAKSCreate || selector == kAKSLoad) return aks_local_method(client, selector, args);
    if (!scalars) return kIOReturnBadArgument;

    if (selector == kAKSInstallSystem) {
        if (scalars != 4 || !in[0] || in[1] || inputBytes || args->scalarOutputCount) return kIOReturnBadArgument;
        for (auto &candidate : client->bags) {
            if (candidate.handle == in[0]) return aks_install_candidate(&candidate, in[2], in[3]);
        }
        return kIOReturnNotFound;
    }
    if (in[0]) return aks_local_method(client, selector, args);
    if (classKey) {
        return args->structureInputDescriptor ? kIOReturnBadArgument : aks_system_wrap(selector, args);
    }
    if (inputBytes) return kIOReturnBadArgument;

    switch (selector) {
    case kAKSChangeSecret:
        /* Stock non-xART keybagd uses flag 4. Both forms stage a distinct bag. */
        if (scalars != 11 || !out || args->scalarOutputCount != 1 ||
            (in[1] != 0 && in[1] != 4) || in[2] != 0xff ||
            in[7] || in[8] || in[9] || in[10]) return kIOReturnBadArgument;
        return aks_stage_candidate(client, in, out);
    case kAKSVerifySecret:
    case kAKSUnlockDevice:
    case kAKSUnlockBag:
        if (scalars != 3 || args->scalarOutputCount) return kIOReturnBadArgument;
        return aks_authenticate_system(in[1], in[2], selector == kAKSVerifySecret);
    case kAKSGetLockState:
        if (scalars != 1 || !out || args->scalarOutputCount != 1) return kIOReturnBadArgument;
        out[0] = aks_system_flags();
        return kIOReturnSuccess;
    case kAKSGetDeviceState:
    case kAKSGetExtendedState: {
        if (scalars != 1 || args->scalarOutputCount) return kIOReturnBadArgument;
        uint8_t der[128];
        uint8_t flags = aks_system_flags();
        size_t length = aks_state_der(der, flags, (flags & 1) ? 1 : (flags & 2) ? 3 : 0);
        return aks_answer(args, der, length);
    }
    case kAKSUnload:
        return kIOReturnNotPermitted;
    case kAKSSave:
    case kAKSGetBagUUID:
        if (scalars != 1 || args->scalarOutputCount) return kIOReturnBadArgument;
        if (gSystemBag.awaitingLoad || (selector == kAKSSave && !gSystemBag.installed)) return kIOReturnNotReady;
        return selector == kAKSSave ? aks_answer(args, gSystemBag.bag.blob, AKS_BAG_SIZE) :
            aks_answer(args, gSystemBag.bag.blob + 48, 16);
    case kAKSLockDevice:
    case kAKSLockDeviceNow:
    case kAKSLockBag:
        if (scalars != 1 || args->scalarOutputCount) return kIOReturnBadArgument;
        if (gSystemBag.installed) aks_lock(&gSystemBag.bag);
        return kIOReturnSuccess;
    default:
        return kIOReturnUnsupported;
    }
}

static bool
aks_native_selector(uint32_t selector)
{
    switch (selector) {
    case kAKSCreate: case kAKSSave: case kAKSUnload: case kAKSInstallSystem:
    case kAKSLoad: case kAKSGetLockState: case kAKSLockDevice: case kAKSUnlockDevice:
    case kAKSUnlockBag: case kAKSLockBag: case kAKSGetSystem: case kAKSChangeSecret:
    case kAKSGetDeviceState: case kAKSGetBagUUID: case kAKSLockDeviceNow:
    case kAKSGetExtendedState: case kAKSVerifySecret: case kAKSStartFresh:
    case kAKSWrapKey: case kAKSUnwrapKey:
        return true;
    default:
        return false;
    }
}

#endif
