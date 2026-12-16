.. SPDX-License-Identifier: GPL-2.0

Acer Aspire One fan control
==========================

The acerhdf driver reports temperatures and can take over fan control from
firmware on supported systems. The following interactive test exercises fan
control on an Acer Aspire One AOA110.

Running the test
----------------

Boot the kernel under test with acerhdf built as a module and copy its
matching acerhdf.ko to the A110. From a local terminal, run the script as
root from the kernel source tree::

    sudo bash tools/thermal/acerhdf/aoa110-test.sh /tmp/acerhdf.ko

Use --list to display the numbered test cases, or select a single case
with --case. For example, to run only the hot suspend and resume test::

    sudo bash tools/thermal/acerhdf/aoa110-test.sh --case 7 /tmp/acerhdf.ko

The cases are:

1. Load-time enable and three heat/cool cycles.
2. Sysfs enable and three heat/cool cycles.
3. Cold disable and re-enable.
4. Warm disable and re-enable.
5. Cold suspend and cold resume.
6. Hot suspend and cold resume.
7. Hot suspend and hot resume.
8. Unload with the fan forced off. Repeat three times and verify firmware
   control after each unload by reloading with kernel control disabled.
9. Suspend and resume with the zone disabled, then re-enable it.
10. Disable and re-enable within the hysteresis band, approaching it
    once from below and once from above.

The script unloads any existing acerhdf module and loads the supplied
module. It checks the thermal zone and its bound cooling device, sets the
fan-on and fan-off temperatures to 54 and 52 degrees Celsius, and records
the sensor readings, cooling states and operator observations in a log.
Case 10 loads the module with trips at 58 and 51 degrees Celsius. The
wider band gives the script more time to toggle the zone between trips.

The sequence runs three heating and cooling cycles with kernel fan control
selected at module load and three more with it enabled through sysfs. It
then toggles kernel fan control below the lower trip and at the upper trip,
and tests cold and hot resume separately. The suspend variant is selected
by the system's current mem_sleep setting. Each suspend starts with a
ten-second countdown. For cold resume, leave the machine asleep for one
minute before pressing the power button. For hot suspend, the script
keeps the CPU loaded for 30 seconds after the upper trip and through the
countdown. For hot resume, press the power button as soon as the machine
is asleep.
The script stops the load before entering suspend and continues
automatically after wake. It records any difference from the intended
temperature and checks the cooling state against the actual reading.
Outside the hysteresis band, the expected state must appear within five
seconds and while the temperature stays in the corresponding range.
If the reading is within the hysteresis band, it checks the next upper
and lower trip crossings.

The script keeps one load worker per online CPU running during the
upper-trip listening prompt so the machine does not cool before you listen.
Press y, n or ? to answer. The script stops the load when you answer or
after ten seconds. It also stops the load at the test temperature ceiling,
on heating timeout, and before suspending. On exit it attempts to return
fan control to firmware and unloads the test module.

Interpreting the results
------------------------

Cooling state 0 means the driver has forced the fan off. State 1 hands
control to firmware, which may leave the fan quiet. The script logs
audibility separately from the cooling-state checks.

When heating from below the lower trip, state 0 should persist until the
temperature reaches the upper trip. When cooling from the upper trip,
state 1 should persist until the temperature falls below the lower trip. Re-enabling kernel control below
the lower trip should bring back state 0 without waiting for a new trip
crossing. Test that case with the kernel under test, since the behavior
also depends on its bang-bang governor.

Keep the log when reporting a failure. It contains the kernel release,
BIOS version and observed states. The script records any cases it could
not observe, such as cooling through the hysteresis band between samples.

The final result includes cleanup. Exit status 0 means the checks passed.
Exit status 1 indicates a failure. Exit status 2 means at least one check
was skipped or inconclusive. An uncertain or missing audible observation
is inconclusive. An audible fan when the EC reports forced off fails the
check. A quiet fan in firmware AUTO is permitted.
