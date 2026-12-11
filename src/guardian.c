/*
 * guardian: the supervisor. Starts every InfuSafe process, watches their
 * heartbeat pulses, and restarts any process that crashes or hangs.
 *
 * QNX's microkernel keeps each driver and service in its own protected
 * address space, so a crash in one of them cannot corrupt the others. The
 * guardian turns that isolation into recovery:
 *
 *   - safetyd dies  -> FIRST force the pump into a safe stop (devctl), then restart it
 *   - pumpd dies    -> restart; the driver always comes back STOPPED (fail-safe)
 *   - sensord dies  -> restart; safetyd has already tripped "sensor lost" if the pump ran
 *   - a process hangs (no heartbeat for 350 ms) -> SIGKILL, then the same as a crash
 *
 * It also keeps the event log that the dashboard shows.
 */
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/wait.h>
#include "infusion.h"
#include "common.h"

extern char **environ;

typedef struct {
    const char *name;
    pid_t       pid;
    uint64_t    last_beat_ms;
    uint64_t    started_ms;
    uint32_t    restarts;
    uint64_t    window_start_ms;
    uint32_t    window_restarts;
} proc_t;

static proc_t procs[PROC_COUNT] = {
    [PROC_SENSOR] = { "sensord" },
    [PROC_SAFETY] = { "safetyd" },
    [PROC_PUMP]   = { "pumpd" },
    [PROC_DASH]   = { "dashd" },
};

static char     bindir[PATH_MAX];
static uint64_t t0_ms;
static event_t  events[EVENTS_MAX];
static uint32_t ev_head = 0, ev_count = 0;
static pid_t    load_pid = -1;
static uint64_t demo_kill_cycles = 0;   /* ClockCycles() when a demo crash of safetyd was sent */

static void log_event(int level, const char *fmt, ...)
{
    va_list ap;
    event_t *e = &events[ev_head];

    memset(e, 0, sizeof *e);
    e->ms = now_ms() - t0_ms;
    e->level = level;
    va_start(ap, fmt);
    vsnprintf(e->text, sizeof e->text, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[guardian %6llu ms] %s\n", (unsigned long long)e->ms, e->text);
    ev_head = (ev_head + 1) % EVENTS_MAX;
    if (ev_count < EVENTS_MAX) {
        ev_count++;
    }
}

static void store_event(const event_t *in)
{
    event_t *e = &events[ev_head];
    *e = *in;
    e->text[EVENT_TEXT - 1] = '\0';
    e->ms = now_ms() - t0_ms;
    fprintf(stderr, "[guardian %6llu ms] %s\n", (unsigned long long)e->ms, e->text);
    ev_head = (ev_head + 1) % EVENTS_MAX;
    if (ev_count < EVENTS_MAX) {
        ev_count++;
    }
}

static pid_t spawn_bin(const char *name, char *const extra_arg)
{
    char path[PATH_MAX + 64];
    char *argv[3];
    pid_t pid;

    snprintf(path, sizeof path, "%s/%s", bindir, name);
    argv[0] = (char *)name;
    argv[1] = extra_arg;
    argv[2] = NULL;
    if (posix_spawn(&pid, path, NULL, NULL, argv, environ) != 0) {
        log_event(2, "Could not start %s", path);
        return -1;
    }
    return pid;
}

static void start_proc(int id)
{
    proc_t *p = &procs[id];
    p->pid = spawn_bin(p->name, NULL);
    p->started_ms = now_ms();
    p->last_beat_ms = p->started_ms;   /* grace period */
}

/* Put the pump in a safe state when the safety controller is gone. */
static void force_safe_stop(void)
{
    int fd = open(PUMP_PATH, O_RDWR);
    int32_t code = ALARM_SAFETY_LOST;
    pump_status_t ps;

    if (fd == -1) {
        return;
    }
    if (devctl(fd, DCMD_PUMP_GET, &ps, sizeof ps, NULL) == EOK && ps.state == PUMP_RUNNING) {
        devctl(fd, DCMD_PUMP_ALARM, &code, sizeof code, NULL);
        log_event(2, "Safety controller lost: pump forced to SAFE STOP");
    }
    close(fd);
}

static void recover(int id, const char *why)
{
    proc_t *p = &procs[id];
    uint64_t now = now_ms();

    if (now - p->window_start_ms > 10000) {
        p->window_start_ms = now;
        p->window_restarts = 0;
    }
    if (id == PROC_SAFETY) {
        if (demo_kill_cycles != 0) {
            /* How fast did the safety link stop the pump, measured on one clock? */
            int fd = open(PUMP_PATH, O_RDONLY);
            pump_status_t ps;
            if (fd != -1) {
                if (devctl(fd, DCMD_PUMP_GET, &ps, sizeof ps, NULL) == EOK &&
                    ps.state == PUMP_ALARM && ps.alarm == ALARM_SAFETY_LOST &&
                    ps.stop_cycles > demo_kill_cycles) {
                    log_event(2, "Safety link stopped the pump %llu us after safetyd was hit",
                              (unsigned long long)cycles_to_us(ps.stop_cycles - demo_kill_cycles));
                }
                close(fd);
            }
            demo_kill_cycles = 0;
        }
        force_safe_stop();
    }
    if (p->window_restarts >= 5) {
        log_event(2, "%s keeps failing (%s): restart limit reached, staying safe", p->name, why);
        p->pid = -1;
        return;
    }
    p->restarts++;
    p->window_restarts++;
    start_proc(id);
    log_event(1, "%s %s; restarted in %llu ms (pid %d, restart #%u)",
              p->name, why, (unsigned long long)(now_ms() - now), p->pid, p->restarts);
}

static void check_procs(void)
{
    int status, i;
    pid_t pid;
    uint64_t now = now_ms();

    /* reap exited children */
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (pid == load_pid) {
            load_pid = -1;
            continue;
        }
        for (i = 0; i < PROC_COUNT; i++) {
            if (procs[i].pid == pid) {
                char why[48];
                if (WIFSIGNALED(status)) {
                    snprintf(why, sizeof why, "crashed (signal %d)", WTERMSIG(status));
                } else {
                    snprintf(why, sizeof why, "exited (status %d)", WEXITSTATUS(status));
                }
                procs[i].pid = -1;
                recover(i, why);
            }
        }
    }
    /* hung processes (re-read the clock: a restart above may have just reset last_beat_ms) */
    now = now_ms();
    for (i = 0; i < PROC_COUNT; i++) {
        proc_t *p = &procs[i];
        if (p->pid > 0 && now > p->last_beat_ms && now - p->last_beat_ms > HEARTBEAT_TIMEOUT_MS) {
            log_event(1, "%s missed heartbeats for %llu ms: killing it", p->name,
                      (unsigned long long)(now - p->last_beat_ms));
            kill(p->pid, SIGKILL);
            p->last_beat_ms = now;   /* waitpid will report the death */
        }
    }
}

int main(int argc, char **argv)
{
    name_attach_t *att;
    union {
        uint16_t      type;
        struct _pulse pulse;
        msg_hdr_t     hdr;
        event_msg_t   event;
        int_msg_t     im;
    } msg;
    int rcvid, self_coid, i;
    timer_t timer;
    struct sigevent ev;
    struct itimerspec its;
    char tmp[PATH_MAX];

    (void)argc;
    infusafe_progname = "guardian";
    t0_ms = now_ms();
    set_self_priority(PRIO_GUARDIAN, SCHED_FIFO);
    strncpy(tmp, argv[0], sizeof tmp - 1);
    tmp[sizeof tmp - 1] = '\0';
    strncpy(bindir, strchr(tmp, '/') ? dirname(tmp) : ".", sizeof bindir - 1);

    if ((att = name_attach(NULL, NAME_GUARDIAN, 0)) == NULL) {
        perror("name_attach");
        return EXIT_FAILURE;
    }
    log_event(0, "guardian up, supervising from %s", bindir);

    /* start order: driver, controller, sensor, dashboard */
    start_proc(PROC_PUMP);
    usleep(100000);
    start_proc(PROC_SAFETY);
    usleep(100000);
    start_proc(PROC_SENSOR);
    start_proc(PROC_DASH);

    self_coid = ConnectAttach(0, 0, att->chid, _NTO_SIDE_CHANNEL, 0);
    SIGEV_PULSE_INIT(&ev, self_coid, PRIO_GUARDIAN, PULSE_TICK, 0);
    timer_create(CLOCK_MONOTONIC, &ev, &timer);
    memset(&its, 0, sizeof its);
    its.it_value.tv_nsec = 50000000;
    its.it_interval.tv_nsec = 50000000;
    timer_settime(timer, 0, &its, NULL);

    for (;;) {
        rcvid = MsgReceive(att->chid, &msg, sizeof msg, NULL);
        if (rcvid == -1) {
            continue;
        }
        if (handle_system_msg(rcvid, &msg, att)) {
            continue;
        }
        if (rcvid == 0) {
            if (msg.pulse.code == PULSE_HEARTBEAT) {
                int id = msg.pulse.value.sival_int;
                if (id >= 0 && id < PROC_COUNT) {
                    procs[id].last_beat_ms = now_ms();
                }
            } else if (msg.pulse.code == PULSE_TICK) {
                check_procs();
            }
            continue;
        }

        switch (msg.type) {
        case MSG_EVENT:
            store_event(&msg.event.ev);
            MsgReply(rcvid, EOK, NULL, 0);
            break;

        case MSG_EVENTS_GET: {
            static events_reply_t r;
            uint32_t k;
            memset(&r, 0, sizeof r);
            r.count = ev_count;
            for (k = 0; k < ev_count; k++) {
                r.ev[k] = events[(ev_head + EVENTS_MAX - 1 - k) % EVENTS_MAX];
            }
            MsgReply(rcvid, EOK, &r, sizeof r);
            break;
        }

        case MSG_PROCS_GET: {
            procs_reply_t r;
            uint64_t now = now_ms();
            memset(&r, 0, sizeof r);
            r.count = PROC_COUNT;
            r.load_on = load_pid > 0;
            for (i = 0; i < PROC_COUNT; i++) {
                strncpy(r.p[i].name, procs[i].name, sizeof r.p[i].name - 1);
                r.p[i].pid = procs[i].pid;
                r.p[i].alive = procs[i].pid > 0;
                r.p[i].restarts = procs[i].restarts;
                r.p[i].last_beat_ms = now > procs[i].last_beat_ms ? (uint32_t)(now - procs[i].last_beat_ms) : 0;
            }
            MsgReply(rcvid, EOK, &r, sizeof r);
            break;
        }

        case MSG_PROC_KILL: {
            int id = msg.im.arg & 0xff;
            int hang = (msg.im.arg & 0x100) != 0;
            if (id < 0 || id >= PROC_COUNT || procs[id].pid <= 0 || id == PROC_DASH) {
                MsgError(rcvid, EINVAL);
                break;
            }
            MsgReply(rcvid, EOK, NULL, 0);
            if (hang) {
                log_event(1, "DEMO: freezing %s (SIGSTOP) to simulate a hang", procs[id].name);
                kill(procs[id].pid, SIGSTOP);
            } else {
                log_event(1, "DEMO: crashing %s (SIGSEGV)", procs[id].name);
                if (id == PROC_SAFETY) {
                    demo_kill_cycles = ClockCycles();
                }
                kill(procs[id].pid, SIGSEGV);
            }
            break;
        }

        case MSG_LOAD_SET:
            if (msg.im.arg && load_pid <= 0) {
                load_pid = spawn_bin("loadgen", NULL);
                log_event(1, "CPU stress ON: loadgen saturating every CPU at priority %d", PRIO_LOAD);
            } else if (!msg.im.arg && load_pid > 0) {
                kill(load_pid, SIGKILL);
                log_event(0, "CPU stress OFF");
            }
            MsgReply(rcvid, EOK, NULL, 0);
            break;

        default:
            MsgError(rcvid, ENOSYS);
        }
    }
}
