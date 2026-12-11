/*
 * dashd: a small HTTP server (port 8080) serving the live clinical dashboard.
 *
 *   GET  /            the dashboard page
 *   GET  /api/state   JSON snapshot: pump, sensor, safety stats, processes, events
 *   POST /api/cmd?... start=<rate> | stop | reset | fault=occlusion|freeflow|stuck|none
 *                     crash=sensor|safety|pump | hang=sensor|safety|pump | load=0|1
 *
 * It runs at a low priority: it is a convenience, never part of the safety path.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <netinet/in.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include "infusion.h"
#include "druglib.h"
#include "common.h"
#include "index_html.h"   /* generated from www/index.html */

#define PORT 8080

static int coid_of(const char *name, int *cache)
{
    if (*cache == -1) {
        *cache = name_open(name, 0);
    }
    return *cache;
}

static int send_msg(const char *name, int *cache, void *smsg, size_t slen, void *rmsg, size_t rlen)
{
    int coid = coid_of(name, cache);
    if (coid == -1) {
        return -1;
    }
    if (MsgSend(coid, smsg, slen, rmsg, rlen) == -1) {
        name_close(coid);
        *cache = -1;
        return -1;
    }
    return 0;
}

static int safety_coid = -1, sensor_coid = -1, guardian_coid = -1;

static int pump_devctl(int cmd, void *data, size_t len)
{
    int fd = open(PUMP_PATH, O_RDWR);
    int rc;
    if (fd == -1) {
        return -1;
    }
    rc = devctl(fd, cmd, data, len, NULL);
    close(fd);
    return rc == EOK ? 0 : rc;
}

/* ---- tiny string builder ---- */
typedef struct {
    char  *buf;
    size_t len, cap;
} sb_t;

static void sb_printf(sb_t *sb, const char *fmt, ...)
{
    va_list ap;
    int n;
    for (;;) {
        va_start(ap, fmt);
        n = vsnprintf(sb->buf + sb->len, sb->cap - sb->len, fmt, ap);
        va_end(ap);
        if (n >= 0 && (size_t)n < sb->cap - sb->len) {
            sb->len += n;
            return;
        }
        sb->cap *= 2;
        sb->buf = realloc(sb->buf, sb->cap);
    }
}

static void sb_json_str(sb_t *sb, const char *s)
{
    sb_printf(sb, "\"");
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') {
            sb_printf(sb, "\\%c", *s);
        } else if ((unsigned char)*s < 0x20) {
            sb_printf(sb, " ");
        } else {
            sb_printf(sb, "%c", *s);
        }
    }
    sb_printf(sb, "\"");
}

static void build_state(sb_t *sb)
{
    pump_status_t ps;
    sample_msg_t s;
    safety_stats_t st;
    msg_hdr_t h;
    static events_reply_t evs;
    procs_reply_t pr;
    int have_pump, have_sample, have_stats, have_evs, have_procs, i;

    memset(&ps, 0, sizeof ps);
    memset(&s, 0, sizeof s);
    memset(&st, 0, sizeof st);
    memset(&pr, 0, sizeof pr);
    memset(&evs, 0, sizeof evs);

    have_pump = pump_devctl(DCMD_PUMP_GET, &ps, sizeof ps) == 0;
    h.type = MSG_SENSOR_GET;  h.subtype = 0;
    have_sample = send_msg(NAME_SENSOR, &sensor_coid, &h, sizeof h, &s, sizeof s) == 0;
    h.type = MSG_SAFETY_STATS;
    have_stats = send_msg(NAME_SAFETY, &safety_coid, &h, sizeof h, &st, sizeof st) == 0;
    h.type = MSG_EVENTS_GET;
    have_evs = send_msg(NAME_GUARDIAN, &guardian_coid, &h, sizeof h, &evs, sizeof evs) == 0;
    h.type = MSG_PROCS_GET;
    have_procs = send_msg(NAME_GUARDIAN, &guardian_coid, &h, sizeof h, &pr, sizeof pr) == 0;

    sb_printf(sb, "{\"pump\":");
    if (have_pump) {
        sb_printf(sb, "{\"state\":%d,\"alarm\":%d,\"rate\":%d,\"drug\":%d,\"volume_ml\":%.3f}",
                  ps.state, ps.alarm, ps.rate_ml_h, ps.drug, ps.volume_ul / 1000.0);
    } else {
        sb_printf(sb, "null");
    }
    sb_printf(sb, ",\"sensor\":");
    if (have_sample) {
        sb_printf(sb, "{\"seq\":%u,\"pressure\":%.1f,\"flow\":%.1f,\"air\":%.0f}",
                  s.seq, s.pressure_mmhg, s.flow_ml_h, s.air_ul);
    } else {
        sb_printf(sb, "null");
    }
    sb_printf(sb, ",\"safety\":");
    if (have_stats) {
        sb_printf(sb, "{\"samples\":%u,\"alarms\":%u,\"last_alarm\":%d,\"last_latency_us\":%u,"
                      "\"max_latency_us\":%u,\"max_jitter_us\":%u,\"lat_hist\":[",
                  st.samples, st.alarms, st.last_alarm, st.last_latency_us,
                  st.max_latency_us, st.max_jitter_us);
        for (i = 0; i < LAT_BUCKETS; i++) {
            sb_printf(sb, "%s%u", i ? "," : "", st.lat_hist[i]);
        }
        sb_printf(sb, "],\"jitter_hist\":[");
        for (i = 0; i < LAT_BUCKETS; i++) {
            sb_printf(sb, "%s%u", i ? "," : "", st.jitter_hist[i]);
        }
        sb_printf(sb, "]}");
    } else {
        sb_printf(sb, "null");
    }
    sb_printf(sb, ",\"load\":%d,\"procs\":[", have_procs ? pr.load_on : 0);
    if (have_procs) {
        for (i = 0; i < (int)pr.count && i < PROC_COUNT; i++) {
            sb_printf(sb, "%s{\"name\":", i ? "," : "");
            sb_json_str(sb, pr.p[i].name);
            sb_printf(sb, ",\"pid\":%d,\"alive\":%d,\"restarts\":%u,\"beat_ms\":%u}",
                      pr.p[i].pid, pr.p[i].alive, pr.p[i].restarts, pr.p[i].last_beat_ms);
        }
    }
    sb_printf(sb, "],\"events\":[");
    if (have_evs) {
        for (i = 0; i < (int)evs.count && i < EVENTS_MAX; i++) {
            sb_printf(sb, "%s{\"ms\":%llu,\"level\":%d,\"text\":", i ? "," : "",
                      (unsigned long long)evs.ev[i].ms, evs.ev[i].level);
            sb_json_str(sb, evs.ev[i].text);
            sb_printf(sb, "}");
        }
    }
    sb_printf(sb, "]}");
}

static int proc_id_of(const char *v)
{
    if (strncmp(v, "sensor", 6) == 0) return PROC_SENSOR;
    if (strncmp(v, "safety", 6) == 0) return PROC_SAFETY;
    if (strncmp(v, "pump", 4) == 0)   return PROC_PUMP;
    return -1;
}

static int do_cmd(const char *q)
{
    int_msg_t im;
    fault_msg_t fm;
    int32_t rate;
    int id;

    memset(&im, 0, sizeof im);
    memset(&fm, 0, sizeof fm);
    {
        pump_start_t st = { 0, 0, 0, 0 };
        if (sscanf(q, "start=%d&drug=%d&confirm=%d", &st.rate_ml_h, &st.drug, &st.confirm_soft) >= 2) {
            return pump_devctl(DCMD_PUMP_START_DRUG, &st, sizeof st);
        }
    }
    if (sscanf(q, "start=%d", &rate) == 1) {
        return pump_devctl(DCMD_PUMP_START, &rate, sizeof rate);
    }
    if (strncmp(q, "stop", 4) == 0) {
        return pump_devctl(DCMD_PUMP_STOP, NULL, 0);
    }
    if (strncmp(q, "fault=", 6) == 0) {
        const char *v = q + 6;
        fm.hdr.type = MSG_SENSOR_FAULT;
        fm.fault = strncmp(v, "occlusion", 9) == 0 ? FAULT_OCCLUSION :
                   strncmp(v, "freeflow", 8) == 0  ? FAULT_FREE_FLOW :
                   strncmp(v, "stuck", 5) == 0     ? FAULT_STUCK :
                   strncmp(v, "air", 3) == 0       ? FAULT_AIR : FAULT_NONE;
        return send_msg(NAME_SENSOR, &sensor_coid, &fm, sizeof fm, NULL, 0);
    }
    if (strncmp(q, "crash=", 6) == 0 || strncmp(q, "hang=", 5) == 0) {
        int hang = q[0] == 'h';
        id = proc_id_of(q + (hang ? 5 : 6));
        if (id < 0) {
            return -1;
        }
        im.hdr.type = MSG_PROC_KILL;
        im.arg = id | (hang ? 0x100 : 0);
        return send_msg(NAME_GUARDIAN, &guardian_coid, &im, sizeof im, NULL, 0);
    }
    if (strncmp(q, "reset", 5) == 0) {
        msg_hdr_t h = { .type = MSG_SAFETY_ARM, .subtype = 0 };
        return send_msg(NAME_SAFETY, &safety_coid, &h, sizeof h, NULL, 0);
    }
    if (strncmp(q, "load=", 5) == 0) {
        im.hdr.type = MSG_LOAD_SET;
        im.arg = q[5] == '1';
        return send_msg(NAME_GUARDIAN, &guardian_coid, &im, sizeof im, NULL, 0);
    }
    return -1;
}

static void reply(int fd, const char *status, const char *type, const char *body, size_t len)
{
    char hdr[256];
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                     status, type, len);
    write(fd, hdr, n);
    if (len) {
        write(fd, body, len);
    }
}

static void handle(int fd)
{
    char req[2048], method[8], path[512];
    ssize_t n = read(fd, req, sizeof req - 1);

    if (n <= 0) {
        return;
    }
    req[n] = '\0';
    if (sscanf(req, "%7s %511s", method, path) != 2) {
        return;
    }
    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        reply(fd, "200 OK", "text/html; charset=utf-8", index_html, index_html_len);
    } else if (strcmp(path, "/api/state") == 0) {
        sb_t sb = { malloc(8192), 0, 8192 };
        build_state(&sb);
        reply(fd, "200 OK", "application/json", sb.buf, sb.len);
        free(sb.buf);
    } else if (strcmp(path, "/api/drugs") == 0) {
        sb_t sb = { malloc(2048), 0, 2048 };
        int i;
        sb_printf(&sb, "[");
        for (i = 0; i < DRUG_COUNT; i++) {
            sb_printf(&sb, "%s{\"name\":", i ? "," : "");
            sb_json_str(&sb, DRUGS[i].name);
            sb_printf(&sb, ",\"conc\":");
            sb_json_str(&sb, DRUGS[i].concentration);
            sb_printf(&sb, ",\"soft\":%d,\"hard\":%d}", DRUGS[i].soft_max_ml_h, DRUGS[i].hard_max_ml_h);
        }
        sb_printf(&sb, "]");
        reply(fd, "200 OK", "application/json", sb.buf, sb.len);
        free(sb.buf);
    } else if (strncmp(path, "/api/cmd?", 9) == 0 && strcmp(method, "POST") == 0) {
        int rc = do_cmd(path + 9);
        char body[64];
        int n = snprintf(body, sizeof body, "{\"ok\":%s,\"err\":\"%s\"}", rc == 0 ? "true" : "false",
                         rc == 0 ? "" : rc == EDOM ? "hard-limit" : rc == ERANGE ? "soft-limit" :
                         rc == EPERM ? "interlock" : "failed");
        reply(fd, rc == 0 ? "200 OK" : "400 Bad Request", "application/json", body, n);
    } else {
        reply(fd, "404 Not Found", "text/plain", "not found", 9);
    }
}

int main(void)
{
    int s, c, one = 1;
    struct sockaddr_in addr;

    infusafe_progname = "dashd";
    set_self_priority(PRIO_DASH, SCHED_RR);

    s = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&addr, sizeof addr) == -1 || listen(s, 8) == -1) {
        perror("bind/listen");
        return EXIT_FAILURE;
    }
    start_heartbeat(PROC_DASH);
    infusafe_event(0, "dashd up: dashboard on port %d", PORT);

    for (;;) {
        c = accept(s, NULL, NULL);
        if (c == -1) {
            continue;
        }
        handle(c);
        close(c);
    }
}
