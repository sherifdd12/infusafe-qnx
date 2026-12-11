/* Helpers shared by all InfuSafe processes. */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/resource.h>
#include "infusion.h"
#include "common.h"

const char *infusafe_progname = "infusafe";
static int guardian_coid = -1;
static pthread_mutex_t ev_lock = PTHREAD_MUTEX_INITIALIZER;

static int guardian_connect(void)
{
    if (guardian_coid == -1) {
        guardian_coid = name_open(NAME_GUARDIAN, 0);
    }
    return guardian_coid;
}

int infusafe_event(int level, const char *fmt, ...)
{
    event_msg_t m;
    va_list ap;
    int rc;

    memset(&m, 0, sizeof m);
    m.hdr.type = MSG_EVENT;
    m.ev.level = level;
    va_start(ap, fmt);
    vsnprintf(m.ev.text, sizeof m.ev.text, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[%s] %s\n", infusafe_progname, m.ev.text);

    pthread_mutex_lock(&ev_lock);
    if (guardian_connect() == -1) {
        pthread_mutex_unlock(&ev_lock);
        return -1;
    }
    rc = MsgSend(guardian_coid, &m, sizeof m, NULL, 0);
    if (rc == -1 && (errno == EBADF || errno == ESRCH)) {
        /* guardian restarted: reconnect once */
        name_close(guardian_coid);
        guardian_coid = -1;
        if (guardian_connect() != -1) {
            rc = MsgSend(guardian_coid, &m, sizeof m, NULL, 0);
        }
    }
    pthread_mutex_unlock(&ev_lock);
    return rc;
}

void infusafe_event_close(void)
{
    if (guardian_coid != -1) {
        name_close(guardian_coid);
        guardian_coid = -1;
    }
}

/* Safety-chain processes must die fast. When a process crashes, QNX holds it
 * while the dumper writes its core file (tens of ms), and only then closes its
 * descriptors and channels. With RLIMIT_CORE = 0 there is no dump, and the
 * kernel tears the process down at once, so peers learn of the death in
 * about 0.2 ms instead of about 50 ms. */
void no_core_dumps(void)
{
    struct rlimit rl = { 0, 0 };
    setrlimit(RLIMIT_CORE, &rl);
}

int set_self_priority(int prio, int policy)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    return pthread_setschedparam(pthread_self(), policy, &sp);
}

uint64_t cycles_to_us(uint64_t cycles)
{
    static uint64_t cps = 0;
    if (cps == 0) {
        cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    }
    return (cycles * 1000000ULL) / cps;
}

uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* Heartbeat thread: send a pulse to the guardian every HEARTBEAT_PERIOD_MS. */
static void *heartbeat_main(void *arg)
{
    int id = (int)(intptr_t)arg;
    int coid = -1;

    set_self_priority(PRIO_GUARDIAN, SCHED_FIFO);
    for (;;) {
        if (coid == -1) {
            coid = name_open(NAME_GUARDIAN, 0);
        }
        if (coid != -1) {
            if (MsgSendPulse(coid, -1, PULSE_HEARTBEAT, id) == -1) {
                name_close(coid);
                coid = -1;
            }
        }
        usleep(HEARTBEAT_PERIOD_MS * 1000);
    }
    return NULL;
}

int start_heartbeat(int proc_id)
{
    pthread_t tid;
    return pthread_create(&tid, NULL, heartbeat_main, (void *)(intptr_t)proc_id);
}

/* Standard handling of the system messages a name_attach() channel receives.
 * Returns 1 if the message was consumed. */
int handle_system_msg(int rcvid, void *msg, name_attach_t *att)
{
    struct _pulse *p = msg;
    uint16_t type = *(uint16_t *)msg;

    if (rcvid == 0) {
        if (p->code == _PULSE_CODE_DISCONNECT) {
            ConnectDetach(p->scoid);
            return 1;
        }
        if (p->code == _PULSE_CODE_UNBLOCK) {
            return 1;
        }
        return 0;   /* application pulse */
    }
    if (type == _IO_CONNECT) {
        MsgReply(rcvid, EOK, NULL, 0);
        return 1;
    }
    if (type > _IO_BASE && type <= _IO_MAX) {
        MsgError(rcvid, ENOSYS);
        return 1;
    }
    (void)att;
    return 0;
}
