#ifndef SWEET_PTHREAD_COMPAT_H
#define SWEET_PTHREAD_COMPAT_H
#undef BSD_KERNEL_PRIVATE
#undef XNU_KERNEL_PRIVATE
#define __PTHREAD_EXPOSE_INTERNALS__ 1
#define NEEDS_SCHED_CALL_T 1
#define vm_fault vm_fault_external
#define pthread_kern sweet_pthread_kern
#define current_uthread sweet_pthread_current_uthread
#define pthread_start sweet_pthread_start
#define pthread_stop sweet_pthread_stop
extern void *sweet_pthread_log_image __asm("__mh_execute_header");
#define __dso_handle sweet_pthread_log_image
#endif
