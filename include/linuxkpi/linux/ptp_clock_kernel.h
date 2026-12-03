/* PTP: sin soporte en la capa (Plan_Red.md). Como en Linux sin
 * CONFIG_PTP_1588_CLOCK, ptp_clock_register() devuelve NULL (no un error):
 * el driver sigue sin reloj de hardware y no escribe "Failed to register PHC
 * clock (-95)" en el log de cada arranque. */
#ifndef _LKPI_LINUX_PTP_CLOCK_KERNEL_H
#define _LKPI_LINUX_PTP_CLOCK_KERNEL_H
#include <linux/types.h>
#include <linux/err.h>
#include <linux/ktime.h>
#include <linux/time64.h>
#include <linux/device.h>
#define PTP_CLOCK_NAME_LEN 32
struct ptp_clock;
#include <uapi/linux/ptp_clock.h>
enum ptp_clock_events { PTP_CLOCK_ALARM, PTP_CLOCK_EXTTS, PTP_CLOCK_EXTOFF, PTP_CLOCK_PPS, PTP_CLOCK_PPSUSR };
struct ptp_clock_event { int type; int index; union { u64 timestamp; s64 offset; }; };
static inline void ptp_clock_event(struct ptp_clock *ptp, struct ptp_clock_event *event) { }
static inline int ptp_find_pin(struct ptp_clock *ptp, enum ptp_pin_function func, unsigned int chan) { return -1; }
struct ptp_clock_request;
struct ptp_system_timestamp { struct timespec64 pre_ts; struct timespec64 post_ts; int clockid; };
struct system_time_snapshot { u64 cycles; ktime_t real; ktime_t raw; unsigned int clock_was_set_seq; u8 cs_id; u8 cs_was_changed_seq; };
struct system_device_crosststamp;
struct system_device_crosststamp { ktime_t device; ktime_t sys_realtime; ktime_t sys_monoraw; };
struct ptp_clock_request {
	enum { PTP_CLK_REQ_EXTTS, PTP_CLK_REQ_PEROUT, PTP_CLK_REQ_PPS } type;
	union {
		struct { unsigned int index, flags; struct { s64 sec; unsigned int nsec; } start, period; } perout;
		struct { unsigned int index, flags; } extts;
	};
};
struct ptp_clock_info {
	struct module *owner;
	char name[PTP_CLOCK_NAME_LEN];
	s32 max_adj;
	int n_alarm, n_ext_ts, n_per_out, n_pins, pps;
	int (*adjfine)(struct ptp_clock_info *ptp, long scaled_ppm);
	int (*adjtime)(struct ptp_clock_info *ptp, s64 delta);
	int (*gettimex64)(struct ptp_clock_info *ptp, struct timespec64 *ts, struct ptp_system_timestamp *sts);
	int (*settime64)(struct ptp_clock_info *p, const struct timespec64 *ts);
	int (*gettime64)(struct ptp_clock_info *ptp, struct timespec64 *ts);
	int (*getcrosststamp)(struct ptp_clock_info *ptp, struct system_device_crosststamp *cts);
	int (*enable)(struct ptp_clock_info *ptp, struct ptp_clock_request *request, int on);
	long (*do_aux_work)(struct ptp_clock_info *ptp);
};
static inline struct ptp_clock *ptp_clock_register(struct ptp_clock_info *info, struct device *parent)
{ return NULL; }
static inline u64 adjust_by_scaled_ppm(u64 base, long scaled_ppm) { return base; }
static inline s64 diff_by_scaled_ppm(s64 base, long scaled_ppm, s64 *diff) { *diff = 0; return 0; }
static inline int ptp_schedule_worker(struct ptp_clock *ptp, unsigned long delay) { return -EOPNOTSUPP; }
static inline int ptp_clock_unregister(struct ptp_clock *ptp) { return 0; }
static inline int ptp_clock_index(struct ptp_clock *ptp) { return -1; }
static inline void ptp_read_system_prets(struct ptp_system_timestamp *sts) { }
static inline void ptp_read_system_postts(struct ptp_system_timestamp *sts) { }
#endif
