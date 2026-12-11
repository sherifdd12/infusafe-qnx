/*
 * InfuSafe: a fault-tolerant infusion-pump safety stack for QNX 8.0.
 * Shared message definitions for all processes.
 *
 * Process map (all talk through QNX native message passing):
 *
 *   sensord  --MsgSend(sample, 1 kHz)-->  safetyd  --devctl(STOP)-->  pumpd (/dev/pump)
 *      |                                     |                          ^
 *      +-- devctl(GET) ----------------------+--------------------------+
 *   every process --MsgSendPulse(heartbeat)--> guardian (supervisor, restarts crashed processes)
 *   dashd (HTTP :8080) queries everyone and serves the live dashboard
 */
#ifndef INFUSION_H
#define INFUSION_H

#include <stdint.h>
#include <sys/iomsg.h>
#include <devctl.h>

/* ---- names registered with name_attach() ---- */
#define NAME_SAFETY   "infusafe/safety"
#define NAME_SENSOR   "infusafe/sensor"
#define NAME_GUARDIAN "infusafe/guardian"
#define PUMP_PATH     "/dev/pump"

/* ---- priorities (SCHED_FIFO unless noted) ---- */
#define PRIO_SENSOR   60
#define PRIO_SAFETY   58
#define PRIO_PUMP     56
#define PRIO_GUARDIAN 50
#define PRIO_DASH     18   /* round-robin */
#define PRIO_LOAD     15   /* round-robin CPU hogs, below the dashboard */

/* ---- timing ---- */
#define SAMPLE_PERIOD_NS     1000000ULL   /* 1 kHz sensor loop */
#define HEARTBEAT_PERIOD_MS  100
#define HEARTBEAT_TIMEOUT_MS 350
#define SENSOR_TIMEOUT_MS    20           /* safetyd: no sample for 20 ms = sensor lost */

/* ---- pump ---- */
enum pump_state {
    PUMP_STOPPED = 0,   /* idle, safe */
    PUMP_RUNNING = 1,
    PUMP_ALARM   = 2,   /* stopped by the safety controller, needs a nurse to clear */
};

enum alarm_code {
    ALARM_NONE = 0,
    ALARM_OCCLUSION,        /* downstream line blocked: pressure too high */
    ALARM_FREE_FLOW,        /* flow far above the set rate */
    ALARM_SENSOR_LOST,      /* no sensor samples */
    ALARM_SAFETY_LOST,      /* safety controller died: guardian forced a safe stop */
    ALARM_SENSOR_STUCK,     /* sensor value frozen */
    ALARM_AIR_IN_LINE,      /* air bubble at the downstream detector */
};

typedef struct {
    int32_t  state;          /* enum pump_state */
    int32_t  alarm;          /* enum alarm_code */
    int32_t  rate_ml_h;      /* programmed rate */
    int32_t  drug;           /* index into DRUGS[] (include/druglib.h) */
    uint64_t stop_cycles;    /* ClockCycles() when the pump last stopped on an alarm */
    uint64_t volume_ul;      /* volume delivered (micro-litres) */
} pump_status_t;

/* devctl commands on /dev/pump */
#define DCMD_PUMP_GET    __DIOF(_DCMD_MISC, 0x01, pump_status_t)
#define DCMD_PUMP_ALARM  __DIOT(_DCMD_MISC, 0x02, int32_t)   /* safety stop with alarm code */
#define DCMD_PUMP_START  __DIOT(_DCMD_MISC, 0x03, int32_t)   /* start at rate (mL/h), clears alarm */
#define DCMD_PUMP_STOP   __DION(_DCMD_MISC, 0x04)            /* normal stop */
#define DCMD_PUMP_BIND_SAFETY __DION(_DCMD_MISC, 0x05)       /* this fd is the safety controller's link */

/* start with a drug from the library (include/druglib.h); the driver enforces its limits */
typedef struct {
    int32_t drug;            /* index into DRUGS[] */
    int32_t rate_ml_h;
    int32_t confirm_soft;    /* nurse confirmed a rate above the soft limit */
    int32_t reserved;
} pump_start_t;
#define DCMD_PUMP_START_DRUG __DIOT(_DCMD_MISC, 0x06, pump_start_t)
/* START_DRUG errors: EDOM = above the hard limit (refused), ERANGE = above the soft limit, needs confirm_soft */

/* ---- private message types (above the I/O range) ---- */
enum msg_type {
    MSG_SAMPLE = _IO_MAX + 1,  /* sensord -> safetyd */
    MSG_SAFETY_STATS,          /* -> safetyd: get stats */
    MSG_SAFETY_ARM,            /* -> safetyd: re-arm after an alarm is cleared */
    MSG_SENSOR_FAULT,          /* -> sensord: inject a fault */
    MSG_SENSOR_GET,            /* -> sensord: last sample */
    MSG_EVENT,                 /* any -> guardian: log an event */
    MSG_EVENTS_GET,            /* dashd -> guardian: read events */
    MSG_PROCS_GET,             /* dashd -> guardian: process table */
    MSG_PROC_KILL,             /* dashd -> guardian: crash a process (demo) */
    MSG_LOAD_SET,              /* dashd -> guardian: start/stop CPU load */
};

/* pulse codes sent to guardian */
#define PULSE_HEARTBEAT  (_PULSE_CODE_MINAVAIL + 1)   /* value = process id (enum proc_id) */
#define PULSE_TICK       (_PULSE_CODE_MINAVAIL + 2)

enum proc_id { PROC_SENSOR = 0, PROC_SAFETY, PROC_PUMP, PROC_DASH, PROC_COUNT };

typedef struct {
    uint16_t type;
    uint16_t subtype;
} msg_hdr_t;

/* sensor sample */
typedef struct {
    msg_hdr_t hdr;
    uint32_t  seq;
    uint64_t  cycles;          /* ClockCycles() at sampling time */
    float     pressure_mmhg;   /* downstream line pressure */
    float     flow_ml_h;       /* measured flow */
    float     air_ul;          /* air bubble seen by the ultrasonic detector this sample (uL) */
} sample_msg_t;

enum fault_kind {
    FAULT_NONE = 0,
    FAULT_OCCLUSION,
    FAULT_FREE_FLOW,
    FAULT_STUCK,
    FAULT_AIR,
};

typedef struct {
    msg_hdr_t hdr;
    int32_t   fault;           /* enum fault_kind */
} fault_msg_t;

#define LAT_BUCKETS 16         /* histogram of detect->stop latency, bucket i = [2^i, 2^(i+1)) us */

typedef struct {
    uint32_t samples;
    uint32_t alarms;
    uint32_t armed;
    int32_t  last_alarm;
    uint32_t last_latency_us;  /* fault sample -> pump confirmed stopped */
    uint32_t max_latency_us;
    uint32_t max_jitter_us;    /* worst deviation of sample arrival from 1 ms */
    uint32_t lat_hist[LAT_BUCKETS];
    uint32_t alarm_count;      /* histogram total */
    uint32_t jitter_hist[LAT_BUCKETS];
} safety_stats_t;

#define EVENT_TEXT 96
typedef struct {
    uint64_t ms;               /* ms since guardian start */
    int32_t  level;            /* 0 info, 1 warn, 2 alarm */
    char     text[EVENT_TEXT];
} event_t;

typedef struct {
    msg_hdr_t hdr;
    event_t   ev;
} event_msg_t;

#define EVENTS_MAX 32
typedef struct {
    uint32_t count;
    event_t  ev[EVENTS_MAX];   /* newest first */
} events_reply_t;

typedef struct {
    char     name[16];
    int32_t  pid;
    int32_t  alive;
    uint32_t restarts;
    uint32_t last_beat_ms;     /* ms since last heartbeat */
} proc_info_t;

typedef struct {
    uint32_t    count;
    int32_t     load_on;
    proc_info_t p[PROC_COUNT];
} procs_reply_t;

typedef struct {
    msg_hdr_t hdr;
    int32_t   arg;
} int_msg_t;

/* helper used by every process to log to the guardian (best effort) */
int  infusafe_event(int level, const char *fmt, ...);
void infusafe_event_close(void);

#endif
