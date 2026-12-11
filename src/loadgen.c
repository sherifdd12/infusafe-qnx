/*
 * loadgen: saturates every CPU with busy threads at a mid priority, to show
 * that the safety chain (priorities 56-60) is unaffected by heavy load.
 */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include "infusion.h"
#include "common.h"

static volatile unsigned long sink;

static void *spin(void *arg)
{
    unsigned long x = (unsigned long)(intptr_t)arg;
    set_self_priority(PRIO_LOAD, SCHED_RR);
    for (;;) {
        x = x * 1103515245UL + 12345UL;   /* pure CPU work, never blocks */
        sink = x;
    }
    return NULL;
}

int main(void)
{
    int ncpu = _syspage_ptr->num_cpu;
    int i;
    pthread_t tid;

    infusafe_progname = "loadgen";
    for (i = 0; i < ncpu * 2; i++) {
        pthread_create(&tid, NULL, spin, (void *)(intptr_t)(i + 1));
    }
    set_self_priority(PRIO_LOAD, SCHED_RR);
    for (;;) {
        pause();
    }
}
