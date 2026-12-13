// Minimal PID 1 for the throwaway QEMU test initramfs.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    mkdir("/dev", 0755);
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mkdir("/build", 0755);

    if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) < 0) perror("mount /dev");
    if (mount("proc", "/proc", "proc", 0, NULL) < 0) perror("mount /proc");
    if (mount("sysfs", "/sys", "sysfs", 0, NULL) < 0) perror("mount /sys");

    int fd = open("/uinput.ko", O_RDONLY);
    if (fd < 0) {
        perror("open /uinput.ko");
    } else {
        errno = 0;
        int rc = syscall(SYS_finit_module, fd, "", 0);
        printf("finit_module rc=%d errno=%d (%s)\n", rc, errno, strerror(errno));
        close(fd);
    }

    int probe = open("/dev/uinput", O_RDWR);
    if (probe < 0) {
        printf("uinput probe: FAILED: %s\n", strerror(errno));
    } else {
        printf("uinput probe: ok\n");
        close(probe);
    }
    fflush(stdout);

    pid_t pid = fork();
    if (pid == 0) {
        execl("/proxy_test", "proxy_test", "/g915fix", (char *)NULL);
        _exit(127);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    printf("VM TEST STATUS: %s %d\n",
           WIFEXITED(status) ? "exit" : "signal",
           WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
    fflush(stdout);

    sync();
    reboot(RB_POWER_OFF);
    for (;;) pause();
}
