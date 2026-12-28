/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_ARM64_PARAVIRT_H
#define _ASM_ARM64_PARAVIRT_H

#ifdef CONFIG_PARAVIRT

int __init pv_time_init(void);

#if IS_ENABLED(CONFIG_KUNIT) && defined(CONFIG_PARAVIRT_TIME_ACCOUNTING)
u64 arm64_pv_steal_thresh_ns(unsigned int thresh_sec);
bool arm64_pv_steal_check_pause(u64 now_steal, u64 now_mono,
				u64 *last_steal, u64 *last_mono,
				u64 *accum_ns, bool *inited, u64 thresh_ns);
#endif

#else

#define pv_time_init() do {} while (0)

#endif // CONFIG_PARAVIRT

#endif
