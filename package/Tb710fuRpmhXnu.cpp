// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLocks.h>
#include <stdint.h>

namespace {

// DRV2 has three active sets. CPU DDR, USB and WCN share set 2. Protect the
// entire request; checking idle alone leaves a race before the trigger write.
IOLock *gTcs2Lock = nullptr;
IOLock *gIrqEnableLock = nullptr;

IOLock *sharedLock(IOLock **slot)
{
    IOLock *current = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (current) return current;
    IOLock *created = IOLockAlloc();
    if (!created) return nullptr;
    if (__atomic_compare_exchange_n(slot, &current, created, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return created;
    IOLockFree(created);
    return current;
}

} // namespace

extern "C" IOLock *tb710fu_rpmh_tcs2_lock(void)
{
    return sharedLock(&gTcs2Lock);
}

extern "C" uint32_t tb710fu_rpmh_irq_update(uintptr_t address, uint32_t mask, uint32_t value)
{
    IOLock *lock = sharedLock(&gIrqEnableLock);
    if (!lock) return UINT32_MAX;
    IOLockLock(lock);
    auto *irq = reinterpret_cast<volatile uint32_t *>(address);
    const uint32_t before = *irq;
    if (before != UINT32_MAX) {
        *irq = (before & ~mask) | (value & mask);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    IOLockUnlock(lock);
    return before;
}
