#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/priv.h>
#include <security/mac_framework.h>
#include <security/mac_policy.h>

extern void polaris_sandbox_register(void);

static uint64_t sweet_sandbox_seen[5];

static int
sweet_sandbox_put(user_addr_t arg, unsigned idx, const void *val, size_t len)
{
	uint64_t ptr = 0;
	if (arg == USER_ADDR_NULL) {
		return EINVAL;
	}
	int error = copyin(arg + idx * sizeof(uint64_t), &ptr, sizeof(ptr));
	if (error || ptr == 0) {
		return error;
	}
	return copyout(val, (user_addr_t)ptr, len);
}

static int
sweet_sandbox_syscall(struct proc *p, int call, user_addr_t arg)
{
	if (call >= 0 && call < 320 && !(sweet_sandbox_seen[call / 64] & (1ULL << (call % 64)))) {
		sweet_sandbox_seen[call / 64] |= 1ULL << (call % 64);
		char name[32];
		proc_name(proc_pid(p), name, sizeof(name));
		printf("SWEET Sandbox: %s op %d\n", name, call);
	}
	static const char invalid_token[] = "invalid";
	const uint64_t zero64 = 0;
	const uint8_t zero8 = 0;
	int error;

	switch (call) {
	case 4:         /* container path (audit token / pid): none */
		return ENOENT;
	case 5:         /* extension issue */
		return sweet_sandbox_put(arg, 4, invalid_token, sizeof(invalid_token));
	case 6:         /* extension consume */
		(void)sweet_sandbox_put(arg, 2, &zero64, sizeof(zero64));
		return 0;
	case 0x1c:
		return sweet_sandbox_put(arg, 2, &zero64, sizeof(zero64));
	case 0x43:      /* container expected */
		error = sweet_sandbox_put(arg, 0, &zero64, sizeof(zero64));
		if (!error) {
			error = sweet_sandbox_put(arg, 1, &zero64, sizeof(zero64));
		}
		return error;
	case 0x4d:
		return sweet_sandbox_put(arg, 1, &zero8, sizeof(zero8));
	default:
		return 0;
	}
}

static int
sweet_sandbox_priv_grant(kauth_cred_t cred __unused, int priv)
{
	if (priv == PRIV_WORK_INTERVAL) {
		return 0;
	}
	return EPERM;
}

static const struct mac_policy_ops sweet_sandbox_mac_ops = {
	.mpo_policy_syscall = sweet_sandbox_syscall,
	.mpo_priv_grant = sweet_sandbox_priv_grant,
};

static struct mac_policy_conf sweet_sandbox_mac_conf = {
	.mpc_name = "Sandbox",
	.mpc_fullname = "Polaris permissive sandbox stand-in",
	.mpc_ops = &sweet_sandbox_mac_ops,
};

static mac_policy_handle_t sweet_sandbox_mac_handle;

void
polaris_sandbox_register(void)
{
	int error = mac_policy_register(&sweet_sandbox_mac_conf, &sweet_sandbox_mac_handle, NULL);
	printf("SWEET Sandbox: permissive policy %s (%d)\n",
	    error ? "NOT registered" : "registered", error);
}
