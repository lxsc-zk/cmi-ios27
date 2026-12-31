#if defined(ARM64_BOARD_CONFIG_BCM2837)
#include "sweet_pthread_compat.h"
#include "sweet_libpthread/kern/kern_init.c"

_Static_assert(sizeof(struct ksyn_waitq_element) == 56,
    "update SWEET ksyn storage in sys/pthread_internal.h");

#define XNU_KERNEL_PRIVATE 1
#include <kern/startup.h>
#include <pexpert/pexpert.h>

__startup_func
static void
sweet_pthread_register(void)
{
    kern_return_t kr = sweet_pthread_start(NULL, NULL);
    if (kr != KERN_SUCCESS || sweet_pthread_kern == NULL) {
        panic("POLARIS: pthread provider registration failed: %d", kr);
    }
    kprintf("POLARIS pthread: builtin libpthread-539.100.4 registered\n");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND, sweet_pthread_register);
#endif
