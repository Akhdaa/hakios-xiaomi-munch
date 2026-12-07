/* Per-connection native keybag handles and helpers.
 * JopangJovan/hackios-xnu-kernel-umi 2efb96f, 0afc2bf, bde76c3
 */
#ifndef HAKIOS_PASSCODE_CLIENT_H
#define HAKIOS_PASSCODE_CLIENT_H
#include <IOKit/IOLocks.h>
#include <pexpert/pexpert.h>
#include <kern/task.h>
#include <sys/systm.h>
extern "C" {
#include <corecrypto/cchmac.h>
#include <corecrypto/ccsha2.h>
void read_random(void *, u_int);
}
#include "PasscodeAES.h"

static int aks_aes(int decrypt, const uint8_t key[32], uint8_t block[16]) {
    return aks_ct_aes256(decrypt, key, block);
}
static void aks_hmac(const uint8_t *key, size_t kn, const uint8_t *data, size_t dn, uint8_t out[32]) {
    cchmac(ccsha256_di(), kn, key, dn, data, out);
}
static int aks_random(uint8_t *out, size_t size) { read_random(out, (u_int)size); return 0; }
#include "PasscodeCrypto.h"

struct PasscodeBag {
    uint32_t handle;
    uint64_t generation;
    bool staged, loaded;
    bool unlocked, everUnlocked;
    uint8_t blob[AKS_BAG_SIZE], master[32], classC[32];
};
static void
aks_authenticated(PasscodeBag *bag, const uint8_t master[32])
{
    memcpy(bag->master, master, sizeof(bag->master));
    aks_class_key(master, bag->blob + 48, 7, bag->classC);
    bag->unlocked = bag->everUnlocked = true;
}

static void
aks_lock(PasscodeBag *bag)
{
    aks_wipe(bag->master, sizeof(bag->master));
    bag->unlocked = false;
}

static uint8_t
aks_flags(const PasscodeBag *bag)
{
    return (bag->unlocked ? 0 : 1) | (bag->everUnlocked ? 4 : 0);
}

static size_t
aks_state_der(uint8_t out[128], uint8_t flags, uint8_t lockState)
{
    size_t n = 2;
    n = derPut(out, n, "sb", 0);
    n = derPut(out, n, "sr", 0);
    n = derPut(out, n, "ss", flags);
    n = derPut(out, n, "sas", 0);
    n = derPut(out, n, "sfa", 0);
    n = derPut(out, n, "sgs", 0);
    n = derPut(out, n, "sls", lockState);
    n = derPut(out, n, "sgpe", 0);
    n = derPut(out, n, "srcd", 0);
    out[0] = 0x31;
    out[1] = (uint8_t)(n - 2);
    return n;
}

struct PasscodeClient {
    IOLock *lock;
    task_t owner;
    uint32_t sequence;
    PasscodeBag bags[4];
};
static PasscodeClient *aks_alloc(task_t owner) {
    PasscodeClient *s = (PasscodeClient *)IOMallocZero(sizeof(*s));
    if (!s) return NULL;
    s->lock = IOLockAlloc();
    if (!s->lock) { IOFree(s, sizeof(*s)); return NULL; }
    s->owner = owner; task_reference(owner); return s;
}
static void aks_free(PasscodeClient *s) {
    if (!s) return;
    IOLockFree(s->lock); task_deallocate(s->owner);
    aks_wipe(s, sizeof(*s)); IOFree(s, sizeof(*s));
}
static IOReturn aks_secret(uint64_t pointer, uint64_t length, uint8_t out[AKS_MAX_SECRET]) {
    if (!pointer || !length || length > AKS_MAX_SECRET) return kIOReturnBadArgument;
    return copyin((user_addr_t)pointer, out, (size_t)length) ? kIOReturnBadArgument : kIOReturnSuccess;
}
static IOReturn aks_answer(IOExternalMethodArguments *a, const uint8_t *data, size_t len) {
    if (a->structureOutputDescriptor) {
        IOMemoryDescriptor *d = a->structureOutputDescriptor;
        if (d->getLength() < len) return kIOReturnNoSpace;
        IOReturn ret = d->prepare();
        if (ret != kIOReturnSuccess) return ret;
        bool copied = d->writeBytes(0, data, len) == len;
        IOReturn complete = d->complete();
        if (!copied) return kIOReturnIOError;
        if (complete != kIOReturnSuccess) return complete;
        a->structureOutputDescriptorSize = len; return kIOReturnSuccess;
    }
    if (!a->structureOutput || a->structureOutputSize < len) return kIOReturnNoSpace;
    memcpy(a->structureOutput, data, len); a->structureOutputSize = len; return kIOReturnSuccess;
}

/* The caller holds the client mutex; no global/system bag can be selected. */
static IOReturn aks_local_method(PasscodeClient *s, uint32_t selector, IOExternalMethodArguments *a) {
    uint8_t oldpass[AKS_MAX_SECRET] = {0}, newpass[AKS_MAX_SECRET] = {0};
    uint8_t master[32] = {0}, key[32] = {0}, next[AKS_BAG_SIZE] = {0}, result[72] = {0};
    IOReturn ret = kIOReturnBadArgument;
    PasscodeBag *bag = NULL;
    const uint64_t *in = a->scalarInput;
    uint64_t *out = a->scalarOutput;
    size_t n = a->structureInputSize;
    if ((a->scalarInputCount && !in) || a->structureInputDescriptor) goto done;
    if (selector == 2 || selector == 6) {
        if (!out || a->scalarOutputCount != 1 || s->sequence >= 0xfffe) goto done;
        for (unsigned i = 0; i < 4; ++i) if (!s->bags[i].handle) { bag = &s->bags[i]; break; }
        if (!bag) { ret = kIOReturnNoResources; goto done; }
        if (selector == 2) {
            /* Native aks_create_bag(secret, length, type=0, &handle). */
            if (a->scalarInputCount != 6 || in[0] != 0 || in[1] != UINT64_MAX || in[4] || in[5] || n) goto done;
            ret = aks_secret(in[2], in[3], oldpass); if (ret) goto done;
            uint8_t uuid[16];
            aks_random(master, sizeof(master)); aks_random(uuid, sizeof(uuid));
            int failed = aks_seal_bag(oldpass, in[3], uuid, master, next);
            aks_wipe(uuid, sizeof(uuid));
            if (failed) { ret = kIOReturnError; goto done; }
        } else {
            if (a->scalarInputCount || !a->structureInput || !aks_bag_format((const uint8_t *)a->structureInput, n)) goto done;
            memcpy(next, a->structureInput, AKS_BAG_SIZE);
            bag->loaded = true;
        }
        memcpy(bag->blob, next, AKS_BAG_SIZE);
        if (selector == 2) aks_authenticated(bag, master);
        bag->handle = 0x484b0000 | ++s->sequence;
        out[0] = bag->handle; a->scalarOutputCount = 1; ret = kIOReturnSuccess; goto done;
    }
    if (!a->scalarInputCount || !in[0]) goto done;
    for (unsigned i = 0; i < 4; ++i) if (s->bags[i].handle && s->bags[i].handle == in[0]) { bag = &s->bags[i]; break; }
    if (!bag) { ret = kIOReturnNotFound; goto done; }
    switch (selector) {
    case 0x11: case 0x23: {
        if (a->scalarInputCount != 1 || n || a->scalarOutputCount) break;
        uint8_t der[128];
        size_t length = aks_state_der(der, aks_flags(bag), bag->unlocked ? 0 : 1);
        ret = aks_answer(a, der, length);
        break;
    }
    case 0x17:
        if (a->scalarInputCount != 1 || n || a->scalarOutputCount) break;
        ret = aks_answer(a, bag->blob + 48, 16);
        break;
    case 3: /* save: serialize only the authenticated encrypted envelope */
        if (a->scalarInputCount != 1 || n) break;
        ret = aks_answer(a, bag->blob, AKS_BAG_SIZE); break;
    case 4: /* unload */
        if (a->scalarInputCount != 1 || n) break;
        aks_wipe(bag, sizeof(*bag)); ret = kIOReturnSuccess; break;
    case 7: /* public lock flags */
        if (a->scalarInputCount != 1 || !out || a->scalarOutputCount != 1 || n) break;
        out[0] = aks_flags(bag);
        a->scalarOutputCount = 1; ret = kIOReturnSuccess; break;
    case 0x0d: /* lock: destroy the unwrapped master */
        if (a->scalarInputCount != 1 || n) break;
        aks_lock(bag); ret = kIOReturnSuccess; break;
    case 0x0c: /* unlock */
    case 0x69: /* verify without unlocking */
        if (a->scalarInputCount != 3 || n || a->scalarOutputCount) break;
        ret = aks_secret(in[1], in[2], oldpass);
        if (ret) break;
        if (aks_open_bag(bag->blob, AKS_BAG_SIZE, oldpass, in[2], master)) {
            ret = kIOReturnNotPermitted;
            break;
        }
        if (selector == 0x0c) aks_authenticated(bag, master);
        break;
    case 0x0f: /* change-secret: reject unsupported SE/escrow extensions */
        if (a->scalarInputCount != 11 || !out || a->scalarOutputCount != 1 || n || in[1] || in[2] != 0xff ||
            in[7] || in[8] || in[9] || in[10]) break;
        ret = aks_secret(in[3], in[4], oldpass); if (ret) break;
        ret = aks_secret(in[5], in[6], newpass); if (ret) break;
        if (aks_open_bag(bag->blob, AKS_BAG_SIZE, oldpass, in[4], master)) { ret = kIOReturnNotPermitted; break; }
        if (aks_seal_bag(newpass, in[6], bag->blob + 48, master, next)) { ret = kIOReturnError; break; }
        /* Commit only after both authentication and encryption succeed. */
        memcpy(bag->blob, next, AKS_BAG_SIZE); out[0] = 0; a->scalarOutputCount = 1;
        ret = kIOReturnSuccess; break;
    case 0x0a: case 0x0b:
        if (a->scalarInputCount != 2 || in[1] < 1 || in[1] > 12 || !a->structureInput) break;
        if ((in[1] == 7 && !bag->everUnlocked) || (in[1] != 7 && !bag->unlocked)) {
            ret = kIOReturnNotPermitted;
            break;
        }
        if (in[1] == 7) memcpy(key, bag->classC, sizeof(key));
        else aks_class_key(bag->master, bag->blob + 48, (uint32_t)in[1], key);
        if (selector == 0x0a) {
            if (!out || a->scalarOutputCount != 1 || n < 16 || n > 64 || n % 8) break;
            if (aks_wrap(key, (const uint8_t *)a->structureInput, n, result)) { ret = kIOReturnError; break; }
            ret = aks_answer(a, result, n + 8);
            if (!ret) { out[0] = in[1]; a->scalarOutputCount = 1; }
        } else {
            if (n < 24 || n > 72 || n % 8) break;
            if (aks_unwrap(key, (const uint8_t *)a->structureInput, n, result)) { ret = kIOReturnNotPermitted; break; }
            ret = aks_answer(a, result, n - 8);
        }
        break;
    default: ret = kIOReturnUnsupported; break;
    }
done:
    aks_wipe(oldpass, sizeof(oldpass)); aks_wipe(newpass, sizeof(newpass));
    aks_wipe(master, sizeof(master)); aks_wipe(key, sizeof(key));
    aks_wipe(next, sizeof(next)); aks_wipe(result, sizeof(result));
    return ret;
}
#endif
