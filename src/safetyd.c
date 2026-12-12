/*
 * safetyd: the hard real-time safety controller.
 *
 * Receives every 1 kHz sensor sample by QNX message passing, checks the
 * safety rules and, on a violation, stops the pump with a devctl() to
 * /dev/pump. It measures the time from the sensor sample that revealed the
 * fault to the moment the pump driver confirmed the stop, and the jitter of
 * the 1 ms sample stream, and keeps histograms of both.
 *
 * Rules (only while the pump is RUNNING):
 *   occlusion    pressure > 300 mmHg for 3 consecutive samples
 *   free flow    flow > max(1.5 x rate, rate + 50) for 20 consecutive samples
 *   stuck sensor pressure reading identical for 250 consecutive samples
 *   air in line  one bubble >= 50 uL at the downstream detector
 *   sensor lost  no sample for SENSOR_TIMEOUT_MS (checked by a 2 ms timer)
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include "infusion.h"
#include "common.h"

#define OCCLUSION_MMHG      300.0f
#define OCCLUSION_SAMPLES   3
#define FREEFLOW_SAMPLES    20
#define STUCK_SAMPLES       250
#define AIR_BUBBLE_UL       50.0f

static safety_stats_t stats;
static int pump_fd = -1;

static int bucket_of(uint32_t us)
{
    int b = 0;
    while (us > 1 && b < LAT_BUCKETS - 1) {
        us >>= 1;
        b++;
    }
    return b;
}

static int pump_get(pump_status_t *ps)
{
    if (pump_fd == -1) {
        pump_fd = open(PUMP_PATH, O_RDWR);
        if (pump_fd == -1) {
            return -1;
        }
        /* mark this descriptor as the safety link: if we die, the kernel's
         * close of it stops the pump immediately */
        devctl(pump_fd, DCMD_PUMP_BIND_SAFETY, NULL, 0, NULL);
    }
    {
        /* Bounded wait (kernel timeout on send + reply): a dying driver must not
         * stall the 1 kHz safety loop. On a timeout keep the last known state,
         * so the rules keep running, and keep the descriptor (our safety link). */
        static pump_status_t last;
        pump_status_t got;
        uint64_t timeout_ns = 300000;
        int rc;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                     NULL, &timeout_ns, NULL);
        rc = devctl(pump_fd, DCMD_PUMP_GET, &got, sizeof got, NULL);
        if (rc == ETIMEDOUT) {
            *ps = last;
            return 0;
        }
        if (rc != EOK) {
            close(pump_fd);
            pump_fd = -1;
            return -1;
        }
        last = got;
        *ps = got;
    }
    return 0;
}

static const char *alarm_text(int a)
{
    switch (a) {
    case ALARM_OCCLUSION:    return "occlusion";
    case ALARM_FREE_FLOW:    return "free-flow";
    case ALARM_SENSOR_LOST:  return "sensor lost";
    case ALARM_SENSOR_STUCK: return "stuck sensor";
    case ALARM_AIR_IN_LINE:  return "air-in-line";
    }
    return "?";
}

/* Stop the pump; trigger_cycles is when the evidence was sampled. */
static void trip(int alarm, uint64_t trigger_cycles)
{
    int32_t code = alarm;
    uint64_t done, timeout_ns = 300000;
    uint32_t us;
    int rc = -1;

    if (pump_fd != -1) {
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                     NULL, &timeout_ns, NULL);
        rc = devctl(pump_fd, DCMD_PUMP_ALARM, &code, sizeof code, NULL);
    }
    if (pump_fd == -1 || rc != EOK) {
        infusafe_event(2, "SAFETY could not reach /dev/pump for %s alarm", alarm_text(alarm));
        return;
    }
    done = ClockCycles();
    us = (uint32_t)cycles_to_us(done - trigger_cycles);
    stats.alarms++;
    stats.last_alarm = alarm;
    stats.last_latency_us = us;
    if (us > stats.max_latency_us) {
        stats.max_latency_us = us;
    }
    stats.lat_hist[bucket_of(us)]++;
    stats.alarm_count++;
    infusafe_event(2, "SAFETY TRIP: %s, pump stopped %u us after the sample", alarm_text(alarm), us);
}

int main(void)
{
    name_attach_t *att;
    union {
        uint16_t       type;
        struct _pulse  pulse;
        msg_hdr_t      hdr;
        sample_msg_t   sample;
    } msg;
    int rcvid, self_coid;
    timer_t timer;
    struct sigevent ev;
    struct itimerspec its;
    pump_status_t ps;
    uint64_t last_sample_cycles = 0, last_sample_ms = 0;
    uint32_t last_seq = 0;
    float last_pressure = -1.0f;
    int occl_n = 0, ff_n = 0, stuck_n = 0;
    int sensor_lost_reported = 0;

    infusafe_progname = "safetyd";
    set_self_priority(PRIO_SAFETY, SCHED_FIFO);
    no_core_dumps();
    memset(&stats, 0, sizeof stats);

    if ((att = name_attach(NULL, NAME_SAFETY, 0)) == NULL) {
        perror("name_attach");
        return EXIT_FAILURE;
    }

    /* watchdog timer for the sensor stream: pulse every 2 ms */
    self_coid = ConnectAttach(0, 0, att->chid, _NTO_SIDE_CHANNEL, 0);
    SIGEV_PULSE_INIT(&ev, self_coid, PRIO_SAFETY, PULSE_TICK, 0);
    timer_create(CLOCK_MONOTONIC, &ev, &timer);
    memset(&its, 0, sizeof its);
    its.it_value.tv_nsec = 2000000;
    its.it_interval.tv_nsec = 2000000;
    timer_settime(timer, 0, &its, NULL);

    pump_get(&ps);
    start_heartbeat(PROC_SAFETY);
    infusafe_event(0, "safetyd up: occlusion, free-flow, stuck-sensor and sensor-loss rules armed");
    last_sample_ms = now_ms();

    for (;;) {
        rcvid = MsgReceive(att->chid, &msg, sizeof msg, NULL);
        if (rcvid == -1) {
            continue;
        }
        if (handle_system_msg(rcvid, &msg, att)) {
            continue;
        }

        if (rcvid == 0) {
            /* sensor-loss watchdog */
            if (msg.pulse.code == PULSE_TICK) {
                uint64_t gap = now_ms() - last_sample_ms;
                if (gap > SENSOR_TIMEOUT_MS) {
                    if (!sensor_lost_reported && pump_get(&ps) == 0 && ps.state == PUMP_RUNNING) {
                        trip(ALARM_SENSOR_LOST, ClockCycles());
                        sensor_lost_reported = 1;
                    }
                }
            }
            continue;
        }

        switch (msg.type) {
        case MSG_SAMPLE: {
            sample_msg_t *s = &msg.sample;
            MsgReply(rcvid, EOK, NULL, 0);   /* release the sensor immediately */

            stats.samples++;
            if (last_sample_cycles != 0 && s->seq == last_seq + 1 && !sensor_lost_reported) {   /* skip outages and restarts */
                uint32_t dt = (uint32_t)cycles_to_us(s->cycles - last_sample_cycles);
                uint32_t jit = dt > 1000 ? dt - 1000 : 1000 - dt;
                if (jit > stats.max_jitter_us) {
                    stats.max_jitter_us = jit;
                }
                stats.jitter_hist[bucket_of(jit)]++;
            }
            last_sample_cycles = s->cycles;
            last_seq = s->seq;
            last_sample_ms = now_ms();
            sensor_lost_reported = 0;

            if (pump_get(&ps) != 0 || ps.state != PUMP_RUNNING) {
                occl_n = ff_n = stuck_n = 0;
                last_pressure = s->pressure_mmhg;
                break;
            }

            occl_n = s->pressure_mmhg > OCCLUSION_MMHG ? occl_n + 1 : 0;
            {
                float limit = ps.rate_ml_h * 1.5f;
                if (limit < ps.rate_ml_h + 50.0f) {
                    limit = ps.rate_ml_h + 50.0f;
                }
                ff_n = s->flow_ml_h > limit ? ff_n + 1 : 0;
            }
            stuck_n = s->pressure_mmhg == last_pressure ? stuck_n + 1 : 0;
            last_pressure = s->pressure_mmhg;

            if (s->air_ul >= AIR_BUBBLE_UL) {
                trip(ALARM_AIR_IN_LINE, s->cycles);
            } else if (occl_n >= OCCLUSION_SAMPLES) {
                trip(ALARM_OCCLUSION, s->cycles);
                occl_n = 0;
            } else if (ff_n >= FREEFLOW_SAMPLES) {
                trip(ALARM_FREE_FLOW, s->cycles);
                ff_n = 0;
            } else if (stuck_n >= STUCK_SAMPLES) {
                trip(ALARM_SENSOR_STUCK, s->cycles);
                stuck_n = 0;
            }
            break;
        }
        case MSG_SAFETY_STATS:
            MsgReply(rcvid, EOK, &stats, sizeof stats);
            break;
        case MSG_SAFETY_ARM:   /* dashboard "reset stats": start a clean measurement */
            memset(&stats, 0, sizeof stats);
            last_sample_cycles = 0;
            MsgReply(rcvid, EOK, NULL, 0);
            break;
        default:
            MsgError(rcvid, ENOSYS);
        }
    }
}
