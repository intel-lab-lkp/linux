/* SPDX-License-Identifier: GPL-2.0+ */

#define trace_ma_op(a, b) do {} while (0)
#define trace_ma_read(a, b) do { (void)(a); (void)(b); } while (0)
#define trace_ma_read_enabled() false
#define tracepoint_string(str) str
#define trace_ma_write(a, b, c, d) do {} while (0)
