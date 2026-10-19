// SPDX-License-Identifier: GPL-2.0
/// Remove error messages after clk registration failures, because
/// clk_register(), clk_hw_register(), and their variants already log
/// an error when they fail. See commit 12a0fd23e870 ("clk: Print an
/// error when clk registration fails").
//
// Confidence: Medium
// Options: --include-headers

virtual patch
virtual context
virtual org
virtual report

@depends on context@
expression clk;
identifier voidfn;
constant char[] c;
statement S;
@@

clk = \(clk_register\|devm_clk_register\)(...);
if ( IS_ERR(clk) )
{
...
*voidfn(...,c,...);
...
}
else S

@collapse depends on patch@
expression list args;
identifier x;
identifier voidfn;
constant char[] c;
@@

(
-x = clk_register(args);
+return clk_register(args);
|
-x = devm_clk_register(args);
+return devm_clk_register(args);
|
-x = clk_hw_register(args);
+return clk_hw_register(args);
|
-x = devm_clk_hw_register(args);
+return devm_clk_hw_register(args);
|
-x = of_clk_hw_register(args);
+return of_clk_hw_register(args);
)
-if ( \( IS_ERR(x) \| x \| x < 0 \) )
(
-voidfn(...,c,...);
|
-{ voidfn(...,c,...); }
)
-return x;

@depends on collapse && patch@
identifier collapse.x;
type T;
@@

- T x;
  ... when != x
      when strict

@depends on patch@
expression clk;
identifier voidfn;
constant char[] c;
@@

clk = \(clk_register\|devm_clk_register\)(...);
-if ( IS_ERR(clk) )
-voidfn(...,c,...);

@depends on patch@
expression clk, ret;
identifier voidfn;
constant char[] c;
statement S_else;
@@

clk = \(clk_register\|devm_clk_register\)(...);
if ( IS_ERR(clk) )
-{
-ret = PTR_ERR(clk);
-voidfn(...,c,...);
-return ret;
+return PTR_ERR(clk);
-}
else S_else

@bind_loop depends on patch@
expression x, E;
identifier voidfn, n;
constant char[] c;
type T;
statement S, S_else;
@@

  for (...;...;...) {
  ... when != n
- T n;
  ...
- n = E;
  ...
  x = \(clk_register\|devm_clk_register\|clk_hw_register\|devm_clk_hw_register\|of_clk_hw_register\)(...);
  if ( \( IS_ERR(x) \| x \| x < 0 \) )
(
-{
-voidfn(...,c,...,n,...);
S
-}
|
{
...
-voidfn(...,c,...,n,...);
...
}
)
  else S_else
  ... when != n
  }

@depends on patch@
expression clk;
identifier voidfn;
constant char[] c;
statement S, S_else;
@@

clk = \(clk_register\|devm_clk_register\)(...);
if ( IS_ERR(clk) )
(
-{
-voidfn(...,c,...);
S
-}
|
{
...
-voidfn(...,c,...);
...
}
)
else S_else

@r1 depends on org || report@
position p1;
expression clk;
identifier voidfn;
constant char[] c;
statement S;
@@

clk = \(clk_register\|devm_clk_register\)(...);
if ( IS_ERR(clk) )
{
...
voidfn@p1(...,c,...);
...
}
else S

@depends on context@
expression ret;
identifier voidfn;
constant char[] c;
statement S;
@@

ret = \(clk_hw_register\|devm_clk_hw_register\|of_clk_hw_register\)(...);
if ( \( ret \| ret < 0 \) )
{
...
*voidfn(...,c,...);
...
}
else S

@depends on patch@
expression ret;
identifier voidfn;
constant char[] c;
@@

ret = \(clk_hw_register\|devm_clk_hw_register\|of_clk_hw_register\)(...);
-if ( \( ret \| ret < 0 \) )
-voidfn(...,c,...);

@depends on patch@
expression ret;
identifier voidfn;
constant char[] c;
statement S, S_else;
@@

ret = \(clk_hw_register\|devm_clk_hw_register\|of_clk_hw_register\)(...);
if ( \( ret \| ret < 0 \) )
(
-{
-voidfn(...,c,...);
S
-}
|
{
...
-voidfn(...,c,...);
...
}
)
else S_else

@r2 depends on org || report@
position p2;
expression ret;
identifier voidfn;
constant char[] c;
statement S;
@@

ret = \(clk_hw_register\|devm_clk_hw_register\|of_clk_hw_register\)(...);
if ( \( ret \| ret < 0 \) )
{
...
voidfn@p2(...,c,...);
...
}
else S

@script:python depends on org@
p1 << r1.p1;
@@

msg = "line %s is redundant because clk_register() already prints an error on failure" % (p1[0].line)
cocci.print_main(msg, p1)

@script:python depends on report@
p1 << r1.p1;
@@

msg = "line %s is redundant because clk_register() already prints an error on failure" % (p1[0].line)
coccilib.report.print_report(p1[0], msg)

@script:python depends on org@
p2 << r2.p2;
@@

msg = "line %s is redundant because clk_hw_register() already prints an error on failure" % (p2[0].line)
cocci.print_main(msg, p2)

@script:python depends on report@
p2 << r2.p2;
@@

msg = "line %s is redundant because clk_hw_register() already prints an error on failure" % (p2[0].line)
coccilib.report.print_report(p2[0], msg)
