// SPDX-License-Identifier: GPL-2.0-only
/// Check that CPU hotplug state names match their cpuhp_state phase.
//
// Confidence: Medium
// Options: --no-includes --include-headers

virtual report

@r1@
identifier fn =~ "^cpuhp_setup_state(_nocalls)?(_cpuslocked|_multi)?$";
expression state, label, startup, teardown;
position p;
@@
fn@p(state, label, startup, teardown)

@r2@
identifier fn =~ "^__cpuhp_setup_state(_cpuslocked)?$";
expression state, label, invoke, startup, teardown, multi;
position p;
@@
fn@p(state, label, invoke, startup, teardown, multi)

@script:python depends on report@
state << r1.state;
label << r1.label;
startup << r1.startup;
teardown << r1.teardown;
p << r1.p;
@@
PHASE_SUFFIXES = (
    ":prepare",
    ":dead",
    ":starting",
    ":dying",
    ":online",
    ":offline",
    ":predown",
)

s = state.strip()
n = label.strip()
if n.startswith('"') and n.endswith('"'):
    n = n[1:-1]
    expected = None
    if s.endswith(("_PREPARE", "_PREP")):
        expected = (":prepare",)
    elif s == "CPUHP_BP_PREPARE_DYN":
        su = startup.strip()
        td = teardown.strip()
        if su == "NULL" and td != "NULL":
            expected = (":dead",)
        elif su != "NULL":
            expected = (":prepare",)
        else:
            expected = (":prepare", ":dead")
    elif s.endswith("_DEAD"):
        expected = (":dead",)
    elif s.endswith("_STARTING"):
        expected = (":starting",)
    elif s.endswith("_DYING"):
        expected = (":dying",)
    elif s.endswith("_ONLINE") or s == "CPUHP_AP_ONLINE_DYN":
        expected = (":online",)

    if expected and n.endswith(PHASE_SUFFIXES) and not n.endswith(expected):
        coccilib.report.print_report(p[0],
            f"WARNING: cpuhp state {s} uses name \"{n}\" (expected suffix {expected})")

@script:python depends on report@
state << r2.state;
label << r2.label;
startup << r2.startup;
teardown << r2.teardown;
p << r2.p;
@@
PHASE_SUFFIXES = (
    ":prepare",
    ":dead",
    ":starting",
    ":dying",
    ":online",
    ":offline",
    ":predown",
)

s = state.strip()
n = label.strip()
if n.startswith('"') and n.endswith('"'):
    n = n[1:-1]
    expected = None
    if s.endswith(("_PREPARE", "_PREP")):
        expected = (":prepare",)
    elif s == "CPUHP_BP_PREPARE_DYN":
        su = startup.strip()
        td = teardown.strip()
        if su == "NULL" and td != "NULL":
            expected = (":dead",)
        elif su != "NULL":
            expected = (":prepare",)
        else:
            expected = (":prepare", ":dead")
    elif s.endswith("_DEAD"):
        expected = (":dead",)
    elif s.endswith("_STARTING"):
        expected = (":starting",)
    elif s.endswith("_DYING"):
        expected = (":dying",)
    elif s.endswith("_ONLINE") or s == "CPUHP_AP_ONLINE_DYN":
        expected = (":online",)

    if expected and n.endswith(PHASE_SUFFIXES) and not n.endswith(expected):
        coccilib.report.print_report(p[0],
            f"WARNING: cpuhp state {s} uses name \"{n}\" (expected suffix {expected})")
