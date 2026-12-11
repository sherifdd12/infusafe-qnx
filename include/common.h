#ifndef INFUSAFE_COMMON_H
#define INFUSAFE_COMMON_H

#include <stdint.h>
#include <sys/dispatch.h>
#include <sys/syspage.h>

extern const char *infusafe_progname;
int      set_self_priority(int prio, int policy);
void     no_core_dumps(void);
uint64_t cycles_to_us(uint64_t cycles);
uint64_t now_ms(void);
int      start_heartbeat(int proc_id);
int      handle_system_msg(int rcvid, void *msg, name_attach_t *att);

#endif
