// SPDX-License-Identifier: GPL-2.0-only
/// Find struct ctl_table users that keep handler context in extra1/extra2
/// instead of priv.  Context and range limits share these fields, so the
/// reads and writes of one table must be converted together.
///
/// Only forms that cannot be a range limit are reported: reads that yield a
/// struct pointer or an index, and writes of an identifier or a call result.
/// Initializers are checked only in files that already read context, as an
/// address in an initializer can also be a range limit.
///
// Confidence: Moderate
// Options: --no-includes --include-headers
// Keywords: sysctl, ctl_table, extra1, extra2, priv
//
// Usage: make coccicheck MODE=context COCCI=<absolute path of this script>

virtual context

@read_cast depends on context@
const struct ctl_table *C;
identifier S;
@@

(
* (struct S *)C->extra1
|
* (struct S *)C->extra2
|
* (unsigned long)C->extra1
|
* (unsigned long)C->extra2
)

@read_decl depends on context@
const struct ctl_table *C;
identifier S, v;
@@

(
* struct S *v = C->extra1;
|
* struct S *v = C->extra2;
)

@write_idx depends on context@
expression E, i;
identifier V !~ "^SYSCTL_";
@@

(
* E[i].extra1 = V;
|
* E[i].extra2 = V;
)

@write_call depends on context@
expression E, i;
identifier fn;
@@

(
* E[i].extra1 = fn(...);
|
* E[i].extra2 = fn(...);
)

@write_ptr depends on context@
struct ctl_table *C;
identifier V !~ "^SYSCTL_";
@@

(
* C->extra1 = V;
|
* C->extra2 = V;
)

@write_val depends on context@
struct ctl_table T;
identifier V !~ "^SYSCTL_";
@@

(
* T.extra1 = V;
|
* T.extra2 = V;
)

@init1 depends on read_cast || read_decl@
identifier T;
expression A, i;
@@

struct ctl_table T[] = {
	...,
	{
		...,
*		.extra1 = &A[i],
		...
	},
	...
};

@init2 depends on read_cast || read_decl@
identifier T;
expression A, i;
@@

struct ctl_table T[] = {
	...,
	{
		...,
*		.extra2 = &A[i],
		...
	},
	...
};
