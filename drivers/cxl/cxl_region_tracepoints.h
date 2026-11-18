/* SPDX-License-Identifier: GPL-2.0-only */
/****************************************************************************
 * Tracepoints for CXL subsystem
 * Copyright 2026 Advanced Micro Devices, Inc.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 as published
 * by the Free Software Foundation, incorporated herein by reference.
 */

#undef TRACE_SYSTEM
#define TRACE_SYSTEM cxl_unwinding

#include <linux/tracepoint.h>

TRACE_EVENT(cxl_decoder_detach,
	    TP_PROTO(struct device *dev, char *action),
	    TP_ARGS(dev, action),
	    TP_STRUCT__entry(__string(devname, dev->kobj.name)
			     __string(action, action)
	    ),
	    TP_fast_assign(__assign_str(devname);
			   __assign_str(action);
	    ),
	    TP_printk("%s, %s", __get_str(devname), __get_str(action))
);

TRACE_EVENT(cxl_decoder_detach_release_driver,
	    TP_PROTO(struct device *ep),
	    TP_ARGS(ep),
	    TP_STRUCT__entry(__string(devname, ep->kobj.name)),
	    TP_fast_assign(__assign_str(devname);
	    ),
	    TP_printk("%s", __get_str(devname))
);

TRACE_EVENT(cxl_region_release,
	    TP_PROTO(struct device *dev, char *action),
	    TP_ARGS(dev, action),
	    TP_STRUCT__entry(__string(devname, dev->kobj.name)
			     __string(action, action)
	    ),
	    TP_fast_assign(__assign_str(devname);
			   __assign_str(action);
	    ),
	    TP_printk("%s, %s", __get_str(devname), __get_str(action))
);

TRACE_EVENT(cxl_unregister_region,
	    TP_PROTO(struct device *dev, char *action),
	    TP_ARGS(dev, action),
	    TP_STRUCT__entry(__string(devname, dev->kobj.name)
			     __string(action, action)
	    ),
	    TP_fast_assign(__assign_str(devname);
			   __assign_str(action);
	    ),
	    TP_printk("%s, %s", __get_str(devname), __get_str(action))
);

TRACE_EVENT(cxl_endpoint_unregister_region,
	    TP_PROTO(struct device *dev, char *action),
	    TP_ARGS(dev, action),
	    TP_STRUCT__entry(__string(devname, dev->kobj.name)
			     __string(action, action)
	    ),
	    TP_fast_assign(__assign_str(devname);
			   __assign_str(action);
	    ),
	    TP_printk("%s, %s", __get_str(devname), __get_str(action))
);

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE cxl_region_tracepoints

#include <trace/define_trace.h>
