// SPDX-License-Identifier: GPL-2.0-only
// Giving up access to the user's files, with Landlock, a feature of Linux for restricting oneself.
#define _GNU_SOURCE
#include "file_access.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/landlock.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "fvm.h"

#define ALL_RIGHTS ((LANDLOCK_ACCESS_FS_MAKE_SYM << 1) - 1) // those of its first version
#define READING (LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR)

// Where /etc/resolv.conf is, or leads to.
static const char *const readable[] = {
    "/etc", "/run/systemd/resolve", "/run/NetworkManager", "/run/resolvconf", "/mnt/wsl",
};

void give_up_files(void)
{
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || prctl(PR_SET_DUMPABLE, 0, 0, 0, 0))
		_exit(EXIT_FVM_FAILED);
	const struct landlock_ruleset_attr handled = {.handled_access_fs = ALL_RIGHTS};
	int rules = syscall(SYS_landlock_create_ruleset, &handled, sizeof(handled), 0);
	if (rules < 0 && (errno == ENOSYS || errno == EOPNOTSUPP))
		return;
	for (size_t i = 0; i < sizeof(readable) / sizeof(*readable); i++) {
		struct landlock_path_beneath_attr rule = {
		    .allowed_access = READING,
		    .parent_fd = open(readable[i], O_PATH | O_CLOEXEC),
		};
		if (rule.parent_fd < 0)
			continue;
		if (syscall(SYS_landlock_add_rule, rules, LANDLOCK_RULE_PATH_BENEATH, &rule, 0))
			_exit(EXIT_FVM_FAILED);
		close(rule.parent_fd);
	}
	if (syscall(SYS_landlock_restrict_self, rules, 0))
		_exit(EXIT_FVM_FAILED);
	close(rules);
}
