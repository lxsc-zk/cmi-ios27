#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern task_t proc_task(proc_t);
extern int hz;
extern void sweet_sample_task(const char *name, int pid, task_t task);
void sweet_sample_start(void);

static void
sweet_sample_thread(__unused void *arg, __unused wait_result_t wr)
{
	static int chan;
	(void)tsleep(&chan, PZERO, "sweetsmp", 60 * hz);
	for (int i = 0; i < 10; i++) {
		int alive = 0;
		printf("SMP --- sample %d\n", i);
		for (int pid = 1; pid < 400; pid++) {
			proc_t p = proc_find(pid);
			if (p == PROC_NULL) continue;
			alive++;
			if (strnstr(p->p_comm, "SpringBoard", sizeof(p->p_comm)) ||
			    strnstr(p->p_comm, "backboard", sizeof(p->p_comm)) ||
			    strnstr(p->p_comm, "runningboard", sizeof(p->p_comm)) ||
			    strcmp(p->p_comm, "lsd") == 0 ||
			    strcmp(p->p_comm, "installd") == 0 ||
			    strnstr(p->p_comm, "containermanager", sizeof(p->p_comm)) ||
			    strnstr(p->p_comm, "mobileactivation", sizeof(p->p_comm))) {
				task_t task = proc_task(p);
				if (task != TASK_NULL) sweet_sample_task(p->p_comm, pid, task);
			}
			proc_rele(p);
		}
		printf("SMP --- done alive=%d\n", alive);
		(void)tsleep(&chan, PZERO, "sweetsmp", 30 * hz);
	}
}

void
sweet_sample_start(void)
{
	extern boolean_t PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
	int enable_smp = 0;
	PE_parse_boot_argn("polaris_smp", &enable_smp, sizeof(enable_smp));
	if (!enable_smp) return;
	thread_t thread;
	if (kernel_thread_start(sweet_sample_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
