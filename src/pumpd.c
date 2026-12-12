/*
 * pumpd: the infusion pump "driver", a QNX resource manager at /dev/pump.
 *
 *   cat /dev/pump               -> human-readable status
 *   echo "start 120" > /dev/pump
 *   echo "stop" > /dev/pump
 *   devctl(DCMD_PUMP_ALARM)     -> safety stop, used by safetyd (lowest latency path)
 *
 * Safety link: safetyd marks its open file descriptor with DCMD_PUMP_BIND_SAFETY.
 * If safetyd dies for any reason, the QNX process manager closes its descriptors
 * and this driver receives the close (io_close_ocb) at once: the pump stops
 * without waiting for any watchdog or supervisor. The pump also refuses to
 * start while no safety controller is linked (interlock).
 *
 * Fail-safe default: the pump always comes up STOPPED, so a crash and restart
 * of this driver can never resume an infusion on its own.
 */
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include "infusion.h"
#include "druglib.h"
#include "common.h"

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t      io_funcs;
static iofunc_attr_t          attr;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pump_status_t   pump;    /* protected by lock */
static int             pending_alarm_event = 0;   /* logged off the fast path */
static RESMGR_OCB_T   *safety_ocb = NULL;         /* the safety controller's open link */

/* Events are queued and sent to the guardian by the volume thread, never from
 * a resource-manager handler: the guardian itself calls into /dev/pump, so a
 * handler that blocked on the guardian could deadlock with it. */
#define QLEN 8
static char     evq[QLEN][EVENT_TEXT];
static int      evq_level[QLEN];
static unsigned evq_head = 0, evq_tail = 0;

static void pump_log(int level, const char *fmt, ...)
{
    va_list ap;
    pthread_mutex_lock(&lock);
    if (evq_head - evq_tail < QLEN) {
        va_start(ap, fmt);
        vsnprintf(evq[evq_head % QLEN], EVENT_TEXT, fmt, ap);
        va_end(ap);
        evq_level[evq_head % QLEN] = level;
        evq_head++;
    }
    pthread_mutex_unlock(&lock);
}

static const char *state_name(int s)
{
    switch (s) {
    case PUMP_STOPPED: return "STOPPED";
    case PUMP_RUNNING: return "RUNNING";
    case PUMP_ALARM:   return "ALARM";
    }
    return "?";
}

static const char *alarm_name(int a)
{
    switch (a) {
    case ALARM_NONE:         return "none";
    case ALARM_OCCLUSION:    return "occlusion";
    case ALARM_FREE_FLOW:    return "free-flow";
    case ALARM_SENSOR_LOST:  return "sensor-lost";
    case ALARM_SAFETY_LOST:  return "safety-controller-lost";
    case ALARM_SENSOR_STUCK: return "sensor-stuck";
    case ALARM_AIR_IN_LINE:  return "air-in-line";
    }
    return "?";
}

/* ---- pump operations (call with lock held) ---- */
static void pump_alarm(int code)
{
    if (pump.state != PUMP_ALARM) {
        pump.state = PUMP_ALARM;
        pump.alarm = code;
        pump.stop_cycles = ClockCycles();
    }
}

/* Drug-library check. Returns EOK, EINVAL, EDOM (above the hard limit: never
 * runs) or ERANGE (above the soft limit and not confirmed by the nurse). */
static int dose_check(int drug, int rate, int confirm_soft)
{
    if (drug < 0 || drug >= DRUG_COUNT || rate < 1) {
        return EINVAL;
    }
    if (rate > DRUGS[drug].hard_max_ml_h) {
        return EDOM;
    }
    if (rate > DRUGS[drug].soft_max_ml_h && !confirm_soft) {
        return ERANGE;
    }
    return EOK;
}

static int pump_start(int drug, int rate, int confirm_soft)
{
    int rc = dose_check(drug, rate, confirm_soft);
    if (rc != EOK) {
        return rc;
    }
    pump.drug = drug;
    pump.rate_ml_h = rate;
    pump.alarm = ALARM_NONE;
    pump.state = PUMP_RUNNING;
    return EOK;
}

static void pump_stop(void)
{
    pump.state = PUMP_STOPPED;
}

/* ---- read: text status ---- */
static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    char buf[256];
    int len, status;
    size_t nbytes;

    if ((status = iofunc_read_verify(ctp, msg, ocb, NULL)) != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    pthread_mutex_lock(&lock);
    len = snprintf(buf, sizeof buf,
                   "state=%s drug=\"%s\" rate_ml_h=%d alarm=%s volume_ml=%.2f\n",
                   state_name(pump.state), DRUGS[pump.drug].name, pump.rate_ml_h,
                   alarm_name(pump.alarm), pump.volume_ul / 1000.0);
    pthread_mutex_unlock(&lock);

    if (ocb->offset >= len) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }
    nbytes = len - ocb->offset;
    if (nbytes > msg->i.nbytes) {
        nbytes = msg->i.nbytes;
    }
    SETIOV(ctp->iov, buf + ocb->offset, nbytes);
    _IO_SET_READ_NBYTES(ctp, nbytes);
    ocb->offset += nbytes;
    return _RESMGR_NPARTS(1);
}

/* ---- write: text commands ---- */
static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    char buf[64];
    size_t n;
    int status, rate;

    if ((status = iofunc_write_verify(ctp, msg, ocb, NULL)) != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    n = msg->i.nbytes < sizeof buf - 1 ? msg->i.nbytes : sizeof buf - 1;
    if (resmgr_msgread(ctp, buf, n, sizeof msg->i) == -1) {
        return errno;
    }
    buf[n] = '\0';

    status = EOK;
    pthread_mutex_lock(&lock);
    if (sscanf(buf, "start %d", &rate) == 1) {
        status = safety_ocb == NULL ? EPERM : pump_start(0, rate, 0);   /* basic infusion, interlocked */
    } else if (strncmp(buf, "stop", 4) == 0) {
        pump_stop();
    } else {
        status = EINVAL;
    }
    pthread_mutex_unlock(&lock);
    if (status != EOK) {
        return status;
    }
    if (strncmp(buf, "start", 5) == 0) {
        pump_log(0, "Pump started at %d mL/h", rate);
    } else {
        pump_log(0, "Pump stopped by user");
    }
    _IO_SET_WRITE_NBYTES(ctp, msg->i.nbytes);
    return _RESMGR_NPARTS(0);
}

/* ---- devctl: binary fast path ---- */
static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status, code, prev_state;
    void *data;

    if ((status = iofunc_devctl_default(ctp, msg, ocb)) != _RESMGR_DEFAULT) {
        return status;
    }
    data = _DEVCTL_DATA(msg->i);

    switch (msg->i.dcmd) {
    case DCMD_PUMP_GET:
        pthread_mutex_lock(&lock);
        memcpy(data, &pump, sizeof pump);
        pthread_mutex_unlock(&lock);
        memset(&msg->o, 0, sizeof msg->o);
        msg->o.nbytes = sizeof pump;
        return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + sizeof pump);

    case DCMD_PUMP_ALARM:
        code = *(int32_t *)data;
        pthread_mutex_lock(&lock);
        prev_state = pump.state;
        pump_alarm(code);
        if (prev_state != PUMP_ALARM) {
            pending_alarm_event = code;   /* logged by the volume thread, not here */
        }
        pthread_mutex_unlock(&lock);
        break;

    case DCMD_PUMP_BIND_SAFETY:
        pthread_mutex_lock(&lock);
        if (safety_ocb != NULL && safety_ocb != ocb) {
            pthread_mutex_unlock(&lock);
            pump_log(1, "Safety-link bind refused: already linked");
            return EBUSY;
        }
        safety_ocb = ocb;
        pthread_mutex_unlock(&lock);
        pump_log(0, "Safety controller linked to /dev/pump");
        break;

    case DCMD_PUMP_START:        /* basic infusion, no drug */
    case DCMD_PUMP_START_DRUG: {
        pump_start_t req = { 0, 0, 0, 0 };
        if (msg->i.dcmd == DCMD_PUMP_START) {
            req.rate_ml_h = *(int32_t *)data;
        } else {
            req = *(pump_start_t *)data;
        }
        pthread_mutex_lock(&lock);
        status = safety_ocb == NULL ? EPERM : pump_start(req.drug, req.rate_ml_h, req.confirm_soft);   /* interlock */
        pthread_mutex_unlock(&lock);
        if (status == EPERM) {
            pump_log(1, "Start refused: no safety controller linked");
        } else if (status == EDOM) {
            pump_log(2, "HARD LIMIT: %s %d mL/h > max %d mL/h. Start refused",
                     DRUGS[req.drug].name, req.rate_ml_h, DRUGS[req.drug].hard_max_ml_h);
        } else if (status == ERANGE) {
            pump_log(1, "Soft limit: %s %d mL/h > %d mL/h. Nurse must confirm",
                     DRUGS[req.drug].name, req.rate_ml_h, DRUGS[req.drug].soft_max_ml_h);
        }
        if (status != EOK) {
            return status;
        }
        if (req.rate_ml_h > DRUGS[req.drug].soft_max_ml_h) {
            pump_log(1, "Started %s at %d mL/h (soft limit %d confirmed by nurse)",
                     DRUGS[req.drug].name, req.rate_ml_h, DRUGS[req.drug].soft_max_ml_h);
        } else {
            pump_log(0, "Started %s at %d mL/h", DRUGS[req.drug].name, req.rate_ml_h);
        }
        break;
    }

    case DCMD_PUMP_STOP:
        pthread_mutex_lock(&lock);
        pump_stop();
        pthread_mutex_unlock(&lock);
        pump_log(0, "Pump stopped by user");
        break;

    default:
        return ENOSYS;
    }
    memset(&msg->o, 0, sizeof msg->o);
    return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o);
}

/* Every close of a /dev/pump descriptor lands here, including the ones the
 * process manager performs when a client dies. */
static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    pthread_mutex_lock(&lock);
    if (ocb == safety_ocb) {
        safety_ocb = NULL;
        if (pump.state == PUMP_RUNNING) {
            pump_alarm(ALARM_SAFETY_LOST);
            pending_alarm_event = ALARM_SAFETY_LOST;
        }
        if (evq_head - evq_tail < QLEN) {
            evq_level[evq_head % QLEN] = 2;   /* same as pump_log(), lock already held */
            snprintf(evq[evq_head % QLEN], EVENT_TEXT,
                     "Safety link closed by the kernel: safety controller gone");
            evq_head++;
        }
    }
    pthread_mutex_unlock(&lock);
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

/* Integrate delivered volume every 10 ms. */
static void *volume_main(void *arg)
{
    uint64_t nl = 0;   /* nanolitres */
    int ev;
    (void)arg;
    set_self_priority(PRIO_PUMP - 1, SCHED_FIFO);
    for (;;) {
        usleep(10000);
        pthread_mutex_lock(&lock);
        if (pump.state == PUMP_RUNNING) {
            /* rate mL/h over 10 ms = rate * 1e6 nL / 360000 */
            nl += (uint64_t)pump.rate_ml_h * 1000000ULL / 360000ULL;
            pump.volume_ul = nl / 1000ULL;
        }
        ev = pending_alarm_event;
        pending_alarm_event = 0;
        pthread_mutex_unlock(&lock);
        if (ev) {
            infusafe_event(2, "PUMP STOPPED: %s alarm", alarm_name(ev));
        }
        for (;;) {
            char text[EVENT_TEXT];
            int level;
            pthread_mutex_lock(&lock);
            if (evq_tail == evq_head) {
                pthread_mutex_unlock(&lock);
                break;
            }
            memcpy(text, evq[evq_tail % QLEN], EVENT_TEXT);
            level = evq_level[evq_tail % QLEN];
            evq_tail++;
            pthread_mutex_unlock(&lock);
            infusafe_event(level, "%s", text);
        }
    }
    return NULL;
}

int main(void)
{
    dispatch_t *dpp;
    dispatch_context_t *ctp;
    resmgr_attr_t rattr;
    pthread_t tid;

    infusafe_progname = "pumpd";
    set_self_priority(PRIO_PUMP, SCHED_FIFO);
    no_core_dumps();

    memset(&pump, 0, sizeof pump);
    pump.state = PUMP_STOPPED;
    pump.rate_ml_h = 0;

    if ((dpp = dispatch_create()) == NULL) {
        perror("dispatch_create");
        return EXIT_FAILURE;
    }
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = io_read;
    io_funcs.write = io_write;
    io_funcs.devctl = io_devctl;
    io_funcs.close_ocb = io_close_ocb;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);

    if (resmgr_attach(dpp, &rattr, PUMP_PATH, _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr) == -1) {
        perror("resmgr_attach");
        return EXIT_FAILURE;
    }
    pthread_create(&tid, NULL, volume_main, NULL);
    start_heartbeat(PROC_PUMP);
    infusafe_event(0, "pumpd up, %s registered, pump STOPPED (fail-safe default)", PUMP_PATH);

    ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) {
            perror("dispatch_block");
            return EXIT_FAILURE;
        }
        dispatch_handler(ctp);
    }
}
