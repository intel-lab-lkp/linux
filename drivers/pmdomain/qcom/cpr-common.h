/* SPDX-License-Identifier: GPL-2.0 */

#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/math64.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/regulator/consumer.h>

#include "cpr3-regs.h"

enum voltage_change_dir {
	NO_CHANGE,
	DOWN,
	UP,
};

struct cpr_fuse {
	char *ring_osc;
	char *init_voltage;
	char *quotient;
	char *quotient_offset;
};

struct fuse_corner_data {
	int ref_uV;
	int max_uV;
	int min_uV;
	int range_uV;
	/* fuse volt: closed/open loop */
	int volt_cloop_adjust;
	int volt_oloop_adjust;
	int max_volt_scale;
	int max_quot_scale;
	/* fuse quot */
	int quot_offset;
	int quot_scale;
	int quot_adjust;
	/* fuse quot_offset */
	int quot_offset_scale;
	int quot_offset_adjust;
	/* bits of a split quot_offset fuse in its cell, the rest is in "_msb" */
	int quot_offset_lsb_bits;
};

struct fuse_corner {
	int min_uV;
	int max_uV;
	int uV;
	/* fused open-loop voltage before rounding and clamping */
	int fused_uV;
	int quot;
	int step_quot;
	const struct reg_sequence *accs;
	int num_accs;
	u64 max_freq;
	u8 ring_osc_idx;
};

struct corner {
	int min_uV;
	int max_uV;
	int uV;
	int last_uV;
	int quot_adjust;
	u32 save_ctl;
	u32 save_irq;
	u64 freq;
	bool is_open_loop;
	struct fuse_corner *fuse_corner;
};

struct corner_data {
	unsigned int fuse_corner;
	u64 freq;
	int oloop_vadj;
	int cloop_vadj;
};

struct acc_desc {
	unsigned int	enable_reg;
	u32		enable_mask;

	const struct reg_sequence	*config;
	const struct reg_sequence	*settings;
	int			num_regs_per_fuse;
};

struct cpr_acc_desc {
	const struct cpr_desc *cpr_desc;
	const struct acc_desc *acc_desc;
};

int cpr_populate_ring_osc_idx(struct device *dev,
			      struct fuse_corner *fuse_corner,
			      const struct cpr_fuse *cpr_fuse,
			      int num_fuse_corners);
const struct cpr_fuse *cpr_get_fuses(struct device *dev, int tid,
				     unsigned int num_fuse_corners);
int cpr_populate_fuse_common(struct device *dev,
			     struct fuse_corner_data *fdata,
			     const struct cpr_fuse *cpr_fuse,
			     struct fuse_corner *fuse_corner,
			     int step_volt, int init_v_width,
			     int init_v_step);
struct corner *cpr_find_initial_corner(struct device *dev, struct clk *cpu_clk,
				       struct corner *corners, int num_corners);
u32 cpr_get_fuse_corner(struct dev_pm_opp *opp, u32 tid);
u64 cpr_get_opp_hz_for_req(struct dev_pm_opp *ref, struct device *cpu_dev);
int cpr_read_quot_offset(struct device *dev, const char *quot_offset,
			 const struct fuse_corner_data *fdata, u32 *offset);
int cpr_calculate_scaling(struct device *dev,
			  const char *quot_offset,
			  const struct fuse_corner_data *fdata,
			  const struct corner *corner);
int cpr_interpolate(const struct corner *corner, int step_volt,
		    const struct fuse_corner_data *fdata);
int cpr_check_vreg_constraints(struct device *dev, struct regulator *vreg,
			       struct fuse_corner *f);
void cpr_restrict_corner(struct corner *corner, int threshold, int hysteresis,
			 int step);

/*
 * Voltage of a fuse holding a sign-magnitude number of steps from the
 * reference voltage: the highest of its @width bits is the sign.
 */
static inline int cpr_fused_uV(u32 fuse, int width, int step_uV, int ref_uV)
{
	int steps = fuse & (BIT(width - 1) - 1);

	if (fuse & BIT(width - 1))
		steps = -steps;

	return ref_uV + steps * step_uV;
}

/* Interpolate at @f between two set points, like the vendor drivers do */
static inline int cpr_interpolate_linear(u64 f_low, int y_low, u64 f_high,
					 int y_high, u64 f)
{
	if (f_low >= f_high || y_low > y_high || f < f_low || f > f_high)
		return y_high;

	return y_high - (int)div64_u64((u64)(y_high - y_low) * (f_high - f),
				       f_high - f_low);
}

/* Quotient change resulting from @uV with an RO scaling @ro_scale per V */
static inline int cpr_quot_adjustment(int ro_scale, int uV)
{
	return div_s64((s64)ro_scale * uV, 1000000);
}

#define CPR3_LOOP_MAX_THREADS	2

/**
 * struct cpr3_loop_thread_desc - CPR3 thread parameters
 * @sensor_first:     first sensor owned by the thread
 * @sensor_last:      last sensor owned by the thread
 * @consecutive_up:   consecutive up measurements needed for an up request
 * @consecutive_down: consecutive down measurements needed for a down request
 * @up_threshold:     error steps needed to request a voltage increase
 * @down_threshold:   error steps needed to request a voltage decrease
 */
struct cpr3_loop_thread_desc {
	u8 sensor_first;
	u8 sensor_last;
	u8 consecutive_up;
	u8 consecutive_down;
	u8 up_threshold;
	u8 down_threshold;
};

/**
 * struct cpr3_loop_desc - CPR3 software closed-loop parameters
 * @clock_rate:    CPR reference clock rate in Hz
 * @sensor_time:   time in ns for one sensor measurement
 * @loop_time:     delay in ns between measurement intervals
 * @up_down_delay: delay in ns between consecutive up or down requests on
 *                 controllers capable of HW closed loop, 0 on the others
 * @idle_clocks:   idle clock cycles between measurements
 * @step_quot_min: minimum quotient difference per vdd step
 * @step_quot_max: maximum quotient difference per vdd step
 * @count_mode:    sensor counting mode
 * @count_repeat:  number of times each sensor measurement is repeated
 * @num_threads:   number of entries in @threads
 * @threads:       per thread parameters
 */
struct cpr3_loop_desc {
	u32 clock_rate;
	u32 sensor_time;
	u32 loop_time;
	u32 up_down_delay;
	u8 idle_clocks;
	u8 step_quot_min;
	u8 step_quot_max;
	u8 count_mode;
	u32 count_repeat;
	unsigned int num_threads;
	const struct cpr3_loop_thread_desc *threads;
};

/**
 * struct cpr3_loop - CPR3 software closed-loop state
 * @base:    controller registers
 * @desc:    loop parameters
 * @on:      the loop is running
 * @irq_en:  armed step requests
 * @ro_mask: per thread programmed RO mask
 * @quot:    per thread programmed target quotients
 * @gcnt:    gate count of the measurements
 */
struct cpr3_loop {
	void __iomem *base;
	const struct cpr3_loop_desc *desc;
	u32 gcnt;
	bool on;
	u32 irq_en;
	u32 ro_mask[CPR3_LOOP_MAX_THREADS];
	u32 quot[CPR3_LOOP_MAX_THREADS][CPR3_RO_COUNT];
};

enum cpr3_loop_request {
	CPR3_LOOP_NONE,
	CPR3_LOOP_UP,
	CPR3_LOOP_DOWN,
};

void cpr3_loop_init(struct cpr3_loop *loop, void __iomem *base,
		    const struct cpr3_loop_desc *desc, u32 ro_used);
void cpr3_loop_enable(struct cpr3_loop *loop, bool enable);
void cpr3_loop_set_targets(struct cpr3_loop *loop, unsigned int thread,
			   u32 ro_mask, const u32 *quot);
void cpr3_loop_arm(struct cpr3_loop *loop, bool can_up, bool can_down);
enum cpr3_loop_request cpr3_loop_request(struct cpr3_loop *loop);
void cpr3_loop_ack(struct cpr3_loop *loop, bool up, bool stepped,
		   bool can_up, bool can_down);

#define CPR3_AGING_BANKS	2

/**
 * struct cpr3_aging_desc - CPR3 aging sensor parameters
 * @sensor:      the aging sensor
 * @bypass_mask: per bank sensors to bypass while measuring
 * @gcnt_scale:  per mille scaling of the gate count while measuring
 */
struct cpr3_aging_desc {
	unsigned int sensor;
	u32 bypass_mask[CPR3_AGING_BANKS];
	unsigned int gcnt_scale;
};

int cpr3_loop_measure_aging(struct cpr3_loop *loop,
			    const struct cpr3_aging_desc *aging, int *quot_diff);
