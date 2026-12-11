/*
 * victim: opens /dev/lifeline, arms it, then dies in the way you choose.
 *
 *   victim crash   -> writes a timestamp, then dereferences NULL (SIGSEGV)
 *   victim kill    -> writes a timestamp, then SIGKILLs itself
 *   victim exit    -> writes a timestamp, then exits normally
 *
 * Build:  qcc -Vgcc_ntox86_64 -Wall -O2 victim.c -o victim
 */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/neutrino.h>

int main(int argc, char **argv)
{
    const char *how = argc > 1 ? argv[1] : "crash";
    char buf[64];
    int fd = open("/dev/lifeline", O_WRONLY);

    if (fd == -1) {
        perror("open /dev/lifeline");
        return EXIT_FAILURE;
    }
    write(fd, "arm", 3);
    printf("victim %d: armed, now going to %s\n", getpid(), how);
    fflush(stdout);
    sleep(1);

    snprintf(buf, sizeof buf, "t %llu", (unsigned long long)ClockCycles());
    write(fd, buf, strlen(buf));

    if (strcmp(how, "kill") == 0) {
        kill(getpid(), SIGKILL);
    } else if (strcmp(how, "exit") == 0) {
        exit(0);
    }
    *(volatile int *)0 = 1;   /* crash */
    return 0;
}
