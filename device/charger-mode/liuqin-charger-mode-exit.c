// SPDX-License-Identifier: MIT
/* Explicit charger-mode exits: normal boot, bootloader recovery, or clean poweroff. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/reboot.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *action;

	if (argc != 2 ||
	    (strcmp(argv[1], "normal") && strcmp(argv[1], "bootloader") &&
	     strcmp(argv[1], "poweroff"))) {
		fprintf(stderr, "usage: %s normal|bootloader|poweroff\n", argv[0]);
		return 64;
	}
	if (geteuid() != 0) {
		fprintf(stderr, "liuqin-charger-mode-exit: root is required\n");
		return 2;
	}
	action = argv[1];
	sync();
	if (!strcmp(action, "poweroff")) {
		if (syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
			    LINUX_REBOOT_CMD_POWER_OFF, NULL) < 0) {
			fprintf(stderr, "liuqin-charger-mode-exit: poweroff failed: %s\n",
				strerror(errno));
			return 1;
		}
		return 0;
	}
	if (syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
		    LINUX_REBOOT_CMD_RESTART2, action) < 0) {
		fprintf(stderr, "liuqin-charger-mode-exit: %s reboot failed: %s\n",
			action, strerror(errno));
		return 1;
	}
	return 0;
}
