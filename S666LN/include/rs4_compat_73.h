/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Names dropped between 6.18 and 7.3 that the RS4 modules still use.
 * Force-included into the external modules only.
 */
#ifndef _RS4_COMPAT_73_H
#define _RS4_COMPAT_73_H
#ifndef __ASSEMBLY__
#include <linux/types.h>
#include <linux/hex.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/alarmtimer.h>

/* Same semantics as the removed strncpy(): pads, may leave no terminator. */
static inline char *rs4_strncpy(char *dst, const char *src, size_t n)
{
	char *d = dst;

	while (n--) {
		*d++ = *src;
		if (*src)
			src++;
	}
	return dst;
}
#define strncpy(d, s, n)	rs4_strncpy(d, s, n)

#define irq_domain_add_linear(np, size, ops, data) \
	irq_domain_create_linear(of_fwnode_handle(np), size, ops, data)
#define in_irq()	in_hardirq()

/*
 * alarm_start_timer() does not queue an alarm that already expired, while
 * alarm_start() still ran its callback. Retry a moment later in that case.
 */
static inline void rs4_alarm_start(struct alarm *alarm, ktime_t t, bool rel)
{
	while (!alarm_start_timer(alarm, t, rel)) {
		t = ms_to_ktime(1);
		rel = true;
	}
}
#define alarm_start(a, t)		rs4_alarm_start(a, t, false)
#define alarm_start_relative(a, t)	rs4_alarm_start(a, t, true)

#define snd_soc_kcontrol_component(k) \
	((struct snd_soc_component *)snd_kcontrol_chip(k))
#define snd_soc_component_get_dapm(c)	snd_soc_component_to_dapm(c)
#define dapm_kcontrol_get_value(k)	snd_soc_dapm_kcontrol_get_value(k)

#define drm_atomic_state		drm_atomic_commit
#define drm_atomic_state_alloc		drm_atomic_commit_alloc
#define drm_atomic_state_init		drm_atomic_commit_init
#define drm_atomic_state_get		drm_atomic_commit_get
#define drm_atomic_state_put		drm_atomic_commit_put
#define drm_atomic_state_clear		drm_atomic_commit_clear
#define drm_atomic_state_default_clear	drm_atomic_commit_default_clear
#define drm_atomic_state_default_release drm_atomic_commit_default_release
#endif
#endif