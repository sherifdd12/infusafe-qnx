/*
 * sensord: simulated line-pressure and flow sensors, sampled at 1 kHz.
 *
 * A QNX timer delivers a pulse every 1 ms to this process's own channel.
 * On each tick it reads the pump state (devctl on /dev/pump), runs a small
 * physical model of the IV line, and MsgSend()s the sample to safetyd.
 * Because MsgSend is synchronous, safetyd handles every sample at this
 * process's priority (QNX priority inheritance through message passing).
 *
 * Faults can be injected over the infusafe/sensor channel (MSG_SENSOR_FAULT).
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include "infusion.h"
#include "common.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int          fault = FAULT_NONE;     /* protected by lock */
static sample_msg_t last;                   /* protected by lock */

static float noise(void)
{
    return ((float)(rand() % 2001) - 1000.0f) / 1000.0f;   /* -1 .. 1 */
}

/* Control channel: fault injection and "last sample" queries. */
static void *control_main(void *arg)
{
    name_attach_t *att = arg;
    union {
        uint16_t      type;
        struct _pulse pulse;
        fault_msg_t   fault;
        msg_hdr_t     hdr;
    } msg;
    int rcvid;

    set_self_priority(PRIO_DASH + 2, SCHED_RR);

    for (;;) {
        rcvid = MsgReceive(att->chid, &msg, sizeof msg, NULL);
        if (rcvid == -1) {
            continue;
        }
        if (handle_system_msg(rcvid, &msg, att)) {
            continue;
        }
        if (rcvid == 0) {
            continue;
        }
        switch (msg.type) {
        case MSG_SENSOR_FAULT:
            pthread_mutex_lock(&lock);
            fault = msg.fault.fault;
            pthread_mutex_unlock(&lock);
            MsgReply(rcvid, EOK, NULL, 0);
            infusafe_event(1, "Fault injected: %s",
                           msg.fault.fault == FAULT_OCCLUSION ? "line occlusion" :
                           msg.fault.fault == FAULT_FREE_FLOW ? "free flow (valve failure)" :
                           msg.fault.fault == FAULT_STUCK     ? "stuck pressure sensor" :
                           msg.fault.fault == FAULT_AIR       ? "air in the line" : "cleared");
            break;
        case MSG_SENSOR_GET: {
            sample_msg_t copy;
            pthread_mutex_lock(&lock);
            copy = last;
            pthread_mutex_unlock(&lock);
            MsgReply(rcvid, EOK, &copy, sizeof copy);
            break;
        }
        default:
            MsgError(rcvid, ENOSYS);
        }
    }
    return NULL;
}

int main(void)
{
    name_attach_t *att;
    pthread_t tid;
    int chid, self_coid, safety_coid = -1, pump_fd = -1;
    timer_t timer;
    struct sigevent ev;
    struct itimerspec its;
    struct _pulse pulse;
    pump_status_t ps;
    sample_msg_t s;
    float pressure = 0.0f, flow = 0.0f, stuck_value = 0.0f;
    int air_run = 0;
    uint32_t seq = 0;
    int cur_fault, prev_state = PUMP_STOPPED;

    infusafe_progname = "sensord";
    srand((unsigned)time(NULL));
    set_self_priority(PRIO_SENSOR, SCHED_FIFO);
    no_core_dumps();

    /* control channel (lower priority thread) */
    if ((att = name_attach(NULL, NAME_SENSOR, 0)) == NULL) {
        perror("name_attach");
        return EXIT_FAILURE;
    }
    pthread_create(&tid, NULL, control_main, att);

    /* private channel for the 1 kHz timer pulse */
    chid = ChannelCreate(_NTO_CHF_PRIVATE);
    self_coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    SIGEV_PULSE_INIT(&ev, self_coid, PRIO_SENSOR, PULSE_TICK, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &timer) == -1) {
        perror("timer_create");
        return EXIT_FAILURE;
    }
    memset(&its, 0, sizeof its);
    its.it_value.tv_nsec = SAMPLE_PERIOD_NS;
    its.it_interval.tv_nsec = SAMPLE_PERIOD_NS;
    timer_settime(timer, 0, &its, NULL);

    start_heartbeat(PROC_SENSOR);
    infusafe_event(0, "sensord up: pressure + flow sampled at 1 kHz");

    for (;;) {
        if (MsgReceivePulse(chid, &pulse, sizeof pulse, NULL) == -1) {
            continue;
        }
        if (pulse.code != PULSE_TICK) {
            continue;
        }

        /* pump state */
        if (pump_fd == -1 && (seq % 50) == 0) {
            pump_fd = open(PUMP_PATH, O_RDWR);         /* retry every 50 ms */
        }
        if (pump_fd == -1) {
            memset(&ps, 0, sizeof ps);
        } else {
            /* A kernel timeout on this one call: if the driver is busy or dying
             * (a crashing process is held while its core is dumped), keep the last
             * known state instead of stalling the 1 kHz loop. */
            pump_status_t got;
            uint64_t timeout_ns = 300000;
            int rc;
            TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                         NULL, &timeout_ns, NULL);
            rc = devctl(pump_fd, DCMD_PUMP_GET, &got, sizeof got, NULL);
            if (rc == EOK) {
                ps = got;
            } else if (rc != ETIMEDOUT) {
                close(pump_fd);
                pump_fd = -1;
                memset(&ps, 0, sizeof ps);
            }
        }

        pthread_mutex_lock(&lock);
        cur_fault = fault;
        pthread_mutex_unlock(&lock);

        /* physical model of the line */
        if (ps.state == PUMP_RUNNING) {
            float base = 20.0f + ps.rate_ml_h * 0.15f;          /* mmHg */
            float target_flow = (float)ps.rate_ml_h;
            if (cur_fault == FAULT_OCCLUSION) {
                pressure += 0.6f;                               /* rises ~600 mmHg/s */
                target_flow = 0.0f;
            } else {
                pressure += (base - pressure) * 0.05f;
            }
            if (cur_fault == FAULT_FREE_FLOW) {
                target_flow = ps.rate_ml_h * 4.0f + 300.0f;     /* valve failed open */
            }
            flow += (target_flow - flow) * 0.08f;
        } else {
            pressure += (8.0f - pressure) * 0.01f;              /* line relaxes */
            flow += (0.0f - flow) * 0.08f;
            if (prev_state == PUMP_RUNNING && cur_fault != FAULT_STUCK) {
                /* a stopped pump ends occlusion/free-flow faults in the demo */
                pthread_mutex_lock(&lock);
                if (fault == FAULT_OCCLUSION || fault == FAULT_FREE_FLOW || fault == FAULT_AIR) {
                    fault = FAULT_NONE;
                }
                pthread_mutex_unlock(&lock);
            }
        }
        prev_state = ps.state;

        memset(&s, 0, sizeof s);
        s.hdr.type = MSG_SAMPLE;
        s.seq = ++seq;
        s.cycles = ClockCycles();
        if (cur_fault == FAULT_STUCK) {
            if (stuck_value == 0.0f) {
                stuck_value = pressure;
            }
            s.pressure_mmhg = stuck_value;                     /* frozen reading */
        } else {
            stuck_value = 0.0f;
            s.pressure_mmhg = pressure + noise() * 0.8f;
        }
        s.flow_ml_h = flow + noise() * 1.5f;
        if (cur_fault == FAULT_AIR && ps.state == PUMP_RUNNING) {
            air_run++;                                          /* bubble reaches the detector after 0.4 s */
            s.air_ul = air_run >= 400 && air_run < 420 ? 80.0f : 0.0f;
        } else {
            air_run = 0;
        }
        if (s.flow_ml_h < 0) {
            s.flow_ml_h = 0;
        }

        pthread_mutex_lock(&lock);
        last = s;
        pthread_mutex_unlock(&lock);

        /* deliver to the safety controller */
        if (safety_coid == -1 && (seq % 50) == 1) {
            safety_coid = name_open(NAME_SAFETY, 0);   /* retry every 50 ms */
        }
        if (safety_coid != -1 && MsgSend(safety_coid, &s, sizeof s, NULL, 0) == -1) {
            name_close(safety_coid);
            safety_coid = -1;
        }
    }
}
