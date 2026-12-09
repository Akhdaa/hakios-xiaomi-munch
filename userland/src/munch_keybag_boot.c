/* Bring up the RAM system keybag after PID 1 has mounted the RAM data volume.
 * JopangJovan/hackios-xnu-kernel-umi 0afc2bf (system-keybag/ui-controller.c)
 *
 * Stock keybagd --init only loads a saved bag. On a mount without content
 * protection (the ramfs /private/var) it reads systembag.kb with
 * KBSecureSaveObjectNoCrypto, and a missing file is "FATAL KEYBAG ERROR:
 * kb_load", which reboots into recovery (run133, run146). A fresh RAM session
 * has no saved bag, so, as umi's fresh mode, it starts the kernel's empty
 * session and leaves keybagd to launchd: Settings creates the bag later and
 * the on-demand keybagd saves it. --init runs only when a bag is present.
 */
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define KEYBAGD "/usr/libexec/keybagd"

static int
prepare_directory(bool *saved)
{
	struct statfs fs;
	if (statfs("/private/var", &fs) != 0 ||
	    strcmp(fs.f_fstypename, "ramfs") != 0 || strcmp(fs.f_mntonname, "/private/var") != 0) {
		return -1;
	}

	if (mkdir("/private/var/keybags", 0700) != 0 && errno != EEXIST) return -1;
	int fd = open("/private/var/keybags", O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	if (fd < 0) return -1;
	struct stat st;
	int result = -1;
	if (fstat(fd, &st) == 0 && st.st_uid == 0 && fchmod(fd, 0700) == 0) {
		if (fstatat(fd, "systembag.kb", &st, AT_SYMLINK_NOFOLLOW) == 0) {
			/* The stock daemon saves mode 0644 inside the root-only directory. */
			if (S_ISREG(st.st_mode) && st.st_uid == 0 && st.st_nlink == 1 &&
			    ((st.st_mode & 07777) == 0644 || (st.st_mode & 07777) == 0600) && st.st_size > 0) {
				*saved = true;
				result = 0;
			}
		} else if (errno == ENOENT) {
			*saved = false;
			result = 0;
		}
	}
	close(fd);
	return result;
}

static bool
run_keybag_init(void)
{
	pid_t pid = fork();
	if (pid < 0) return false;
	if (pid == 0) {
		if (setenv("__CFPREFERENCES_AVOID_DAEMON", "1", 1) == 0 &&
		    setenv("__CF_USER_TEXT_ENCODING", "0x0:0:0", 1) == 0) {
			execl(KEYBAGD, KEYBAGD, "--init", (char *)NULL);
		}
		fprintf(stderr, "passcode: exec keybagd --init failed: %s\n", strerror(errno));
		_exit(127);
	}

	int status;
	for (unsigned attempt = 0; attempt < 60; ++attempt) {
		pid_t waited = waitpid(pid, &status, WNOHANG);
		if (waited == pid) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
		if (waited < 0 && errno != EINTR) return false;
		sleep(1);
	}
	fputs("passcode: keybagd --init timed out\n", stderr);
	kill(pid, SIGKILL);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
	return false;
}

int
main(void)
{
	if (getppid() != 1 || geteuid() != 0) return 1;

	bool saved;
	if (prepare_directory(&saved) != 0) {
		fputs("passcode: cannot prepare the private RAM keybag directory\n", stderr);
		return 1;
	}

	/* The kernel registers AppleKeyStore asynchronously (registerService()): in run132 this ran
	 * first and found nothing. Look again for up to 10 s before giving up. */
	io_service_t service = IO_OBJECT_NULL;
	for (unsigned attempt = 0; attempt < 40 && service == IO_OBJECT_NULL; ++attempt) {
		service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("AppleKeyStore"));
		if (service == IO_OBJECT_NULL) usleep(250000);
	}
	io_connect_t connection = IO_OBJECT_NULL;
	if (service == IO_OBJECT_NULL) {
		fputs("passcode: AppleKeyStore is unavailable\n", stderr);
		return 1;
	}
	kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, &connection);
	IOObjectRelease(service);
	if (result == KERN_SUCCESS) {
		uint64_t systemHandle = 0;
		uint32_t count = 1;
		result = IOConnectCallScalarMethod(connection, 0x0e, NULL, 0, &systemHandle, &count);
		if (result == kIOReturnNotFound && !saved) {
			/* Only PID 1's bootstrap opens a verified empty session. */
			const uint64_t fresh = 0x484b414b;
			result = IOConnectCallScalarMethod(connection, 0x7c, &fresh, 1, NULL, NULL);
		} else if (result == kIOReturnNotFound && saved) {
			result = KERN_SUCCESS;
		} else if (result == KERN_SUCCESS) {
			result = kIOReturnNotReady;
		}
	}
	if (result != KERN_SUCCESS) {
		fprintf(stderr, "passcode: RAM keybag bootstrap failed (0x%08x)\n", (unsigned)result);
		if (connection != IO_OBJECT_NULL) IOServiceClose(connection);
		return 1;
	}
	if (saved) {
		fputs("passcode: running stock keybagd --init (RAM bag present)\n", stderr);
	} else {
		fputs("passcode: fresh RAM session, no saved bag; keybagd --init is not run\n", stderr);
	}
	uint64_t systemHandle = UINT64_MAX, flags = 0;
	uint32_t count = 1;
	bool initialized = (!saved || run_keybag_init()) &&
	    IOConnectCallScalarMethod(connection, 0x0e, NULL, 0, &systemHandle, &count) == KERN_SUCCESS &&
	    count == 1 && systemHandle == 0;
	if (initialized) {
		count = 1;
		initialized = IOConnectCallScalarMethod(connection, 7, &systemHandle, 1, &flags, &count) == KERN_SUCCESS &&
		    count == 1 && flags == (saved ? 1 : 6);
	}
	IOServiceClose(connection);
	if (!initialized) {
		fputs(saved ? "passcode: keybagd --init did not reach the expected keybag state\n" :
		    "passcode: the fresh RAM session did not reach the no-passcode state\n", stderr);
		return 1;
	}
	return 0;
}
