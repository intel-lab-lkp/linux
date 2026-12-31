/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2013 Samsung Electronics Co., Ltd.
 * Sylwester Nawrocki <s.nawrocki@samsung.com>
 */

struct clk_hw;
struct device;

#if IS_ENABLED(CONFIG_KUNIT)
int clk_pm_runtime_resume_and_get(struct device *dev);
void clk_pm_runtime_put_sync(struct device *dev);
#endif

#if defined(CONFIG_OF) && defined(CONFIG_COMMON_CLK)
struct clk_hw *of_clk_get_hw(struct device_node *np,
				    int index, const char *con_id);
#else /* !CONFIG_COMMON_CLK || !CONFIG_OF */
static inline struct clk_hw *of_clk_get_hw(struct device_node *np,
				    int index, const char *con_id)
{
	return ERR_PTR(-ENOENT);
}
#endif

struct clk_hw *clk_find_hw(const char *dev_id, const char *con_id);

#ifdef CONFIG_COMMON_CLK
struct clk *clk_hw_create_clk(struct clk_hw *hw, const char *dev_id,
			      const char *con_id, struct module *owner);
void __clk_put(struct clk *clk);
#else
/* All these casts to avoid ifdefs in clkdev... */
static inline struct clk *
clk_hw_create_clk(struct clk_hw *hw, const char *dev_id, const char *con_id,
		  struct module *owner)
{
	return (struct clk *)hw;
}
static inline void __clk_put(struct clk *clk) { }

#endif
