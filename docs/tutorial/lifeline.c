/*
 * lifeline: a minimal QNX 8.0 resource manager at /dev/lifeline that notices,
 * at once and with no polling, when a client process dies.
 *
 * A client opens /dev/lifeline and writes "arm". From then on its open file
 * descriptor is a "lifeline". When the client exits or crashes, the QNX process
 * manager closes the descriptor for it, and this server receives the close in
 * io_close_ocb(). If the client wrote "t <cycles>" just before it crashed, the
 * server prints how long the notification took.
 *
 * Build:  qcc -Vgcc_ntox86_64 -Wall -O2 lifeline.c -o lifeline
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

/* Our own OCB: the standard iofunc OCB plus a few fields per open(). */
typedef struct {
    iofunc_ocb_t base;      /* must be first */
    int          armed;
    pid_t        pid;
    uint64_t     t_cycles;  /* last timestamp the client sent */
} lifeline_ocb_t;

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t      io_funcs;
static iofunc_attr_t          attr;
static iofunc_funcs_t         ocb_funcs;
static iofunc_mount_t         ll_mount;

static IOFUNC_OCB_T *ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *a)
{
    lifeline_ocb_t *o = calloc(1, sizeof *o);
    if (o != NULL) {
        o->pid = ctp->info.pid;   /* who opened us */
    }
    return (IOFUNC_OCB_T *)o;
}

static void ocb_free(IOFUNC_OCB_T *ocb)
{
    free(ocb);
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    lifeline_ocb_t *o = (lifeline_ocb_t *)ocb;
    char buf[64];
    size_t n;
    int status;

    if ((status = iofunc_write_verify(ctp, msg, ocb, NULL)) != EOK) {
        return status;
    }
    n = _IO_WRITE_GET_NBYTES(msg);
    if (n >= sizeof buf) {
        n = sizeof buf - 1;
    }
    if (resmgr_msgget(ctp, buf, n, sizeof msg->i) == -1) {
        return errno;
    }
    buf[n] = '\0';

    if (strncmp(buf, "arm", 3) == 0) {
        o->armed = 1;
        printf("lifeline: pid %d armed\n", o->pid);
    } else if (buf[0] == 't') {
        o->t_cycles = strtoull(buf + 1, NULL, 10);
    }
    _IO_SET_WRITE_NBYTES(ctp, n);
    return EOK;
}

/* Every close lands here: a normal close(), exit(), or the process manager
 * cleaning up after a crash. */
static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    lifeline_ocb_t *o = (lifeline_ocb_t *)ocb;

    if (o->armed) {
        if (o->t_cycles != 0) {
            uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
            uint64_t dt = ClockCycles() - o->t_cycles;
            printf("lifeline: pid %d is gone, noticed %llu us after its last message\n",
                   o->pid, (unsigned long long)(dt * 1000000ULL / cps));
        } else {
            printf("lifeline: pid %d is gone\n", o->pid);
        }
        fflush(stdout);
        /* A real system acts here: stop a motor, release a lock, fail over... */
    }
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

int main(void)
{
    dispatch_t *dpp;
    dispatch_context_t *ctp;

    if ((dpp = dispatch_create()) == NULL) {
        perror("dispatch_create");
        return EXIT_FAILURE;
    }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.write = io_write;
    io_funcs.close_ocb = io_close_ocb;

    /* Hook our own OCB allocator through a mount structure. */
    ocb_funcs.nfuncs = _IOFUNC_NFUNCS;
    ocb_funcs.ocb_calloc = ocb_calloc;
    ocb_funcs.ocb_free = ocb_free;
    memset(&ll_mount, 0, sizeof ll_mount);
    ll_mount.funcs = &ocb_funcs;

    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    attr.mount = &ll_mount;

    if (resmgr_attach(dpp, NULL, "/dev/lifeline", _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr) == -1) {
        perror("resmgr_attach");
        return EXIT_FAILURE;
    }
    printf("lifeline: serving /dev/lifeline\n");
    fflush(stdout);

    ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) {
            perror("dispatch_block");
            return EXIT_FAILURE;
        }
        dispatch_handler(ctp);
    }
}
