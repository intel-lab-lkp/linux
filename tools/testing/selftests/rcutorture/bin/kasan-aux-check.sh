#!/bin/bash
# SPDX-License-Identifier: GPL-2.0+
#
# Verify the intentional rcutorture KASAN report and remove its diagnostics.
# Flavors without callback operations must instead show the expected skip.
# Leave all other console output for the usual torture error checks.
#
# Authors: Kunwu Chan <kunwu.chan@gmail.com>
#
# Usage: kasan-aux-check.sh console.log flavor

if test "$#" -ne 2 || ! test -r "$1"
then
	echo "Usage: $0 console.log flavor" >&2
	exit 1
fi

awk -v flavor="$2" '
BEGIN {
	timestamp = "[[:space:]]*[0-9]+\\.[0-9]+";
	caller = "[[:space:]]*[CT][[:space:]]*[0-9]+";
	log_prefix = "^[[:space:]]*\\[(" timestamp "|" caller ")\\][[:space:]]*";
	frame_prefix = "^(\\[<[[:xdigit:]]+>\\][[:space:]]*)?\\??[[:space:]]*";
	frame_suffix = "([.][[:alnum:]_.]+)?\\+0x[[:xdigit:]]+/0x[[:xdigit:]]+([[:space:]]|$)";
	test_name = "rcutorture: WARN: KASAN aux-stack call_" flavor "()";
	success = flavor "-torture:--- End of test: SUCCESS: ";
	skip_name = "rcutorture: " flavor " has no callback/barrier ops, skipping KASAN test";
	skip_mode = flavor ~ /^(tasks-rude|busted|trivial(-preempt)?)$/;
}

function fail(message)
{
	print "kasan-aux-check.sh: " message " at line " NR > "/dev/stderr";
	failed = 1;
	exit 1;
}

# Strip printk timestamps/caller IDs for matching, retaining the original line.
function message(line)
{
	sub(/\r$/, "", line);
	sub(/^<[0-9]+>/, "", line);
	while (sub(log_prefix, "", line))
		;
	sub(/^[[:space:]]+/, "", line);
	sub(/[[:space:]]+$/, "", line);
	return line;
}

function frame(line, symbol)
{
	return line ~ (frame_prefix symbol frame_suffix);
}

{
	line = message($0);
	if (skip_mode) {
		if (line == skip_name) {
			if (++skips != 1 || succeeded)
				fail("unexpected or late skip message");
		} else if (line ~ /skipping KASAN test|KASAN aux-stack test skipped|not testing KASAN aux stack/)
			fail("unexpected skip message");
		if (line ~ /End of test: SUCCESS:/) {
			if (index(line, success) != 1 || ++succeeded != 1 || skips != 1)
				fail("unexpected SUCCESS marker");
		} else if (line ~ /End of test:/)
			fail("unexpected test result");
		if (line ~ /^rcutorture: WARN: KASAN aux-stack/ || line ~ /BUG: KASAN:/)
			fail("unexpected aux-stack test output");
		print;
		next;
	}
	if (line ~ /skipping KASAN test|KASAN aux-stack test skipped|not testing KASAN aux stack/)
		fail("KASAN test was skipped");
	if (line ~ /^rcutorture: WARN: KASAN aux-stack call_[-[:alnum:]_]+\(\) test starting\.$/) {
		if (line != test_name " test starting." ||
		    ++started != 1 || reports || completed || succeeded)
			fail("unexpected test start");
		next;
	}
	if (line ~ /^rcutorture: WARN: KASAN aux-stack call_[-[:alnum:]_]+\(\) test complete\.$/) {
		if (line != test_name " test complete." ||
		    ++completed != 1 || started != 1 || reports != 1 || in_report)
			fail("unexpected test completion");
		next;
	}
	if (line ~ /End of test: SUCCESS:/) {
		if (index(line, success) != 1 ||
		    ++succeeded != 1 || completed != 1 || in_report)
			fail("unexpected SUCCESS marker");
	}
	else if (line ~ /End of test:/)
		fail("unexpected test result");
	if (line ~ /BUG: KASAN:/) {
		if (line !~ ("^BUG: KASAN: slab-use-after-free in rcu_test_kasan" frame_suffix))
			fail("unexpected KASAN report");
		if (in_report || !separator || started != 1 || completed || ++reports != 1)
			fail("unexpected or unbounded KASAN report");
		report_separator = message(separator);
		printf "%s", before_report;
		before_report = "";
		separator = "";
		in_report = 1;
		next;
	}
	if (in_report) {
		if (line == report_separator) {
			if (reads != 1 || traces != 1 || aux_stacks != 1 || !test_frame)
				fail("incomplete KASAN report or missing caller in auxiliary stack");
			in_report = 0;
			next;
		}
		if (line ~ /^(Read|Write) of size /) {
			if (line !~ /^Read of size 1 at addr / || ++reads != 1)
				fail("unexpected KASAN access");
		}
		if (line == "Last potentially related work creation:") {
			if (++aux_stacks != 1)
				fail("duplicate auxiliary stack");
			in_aux = 1;
		}
		else if (in_aux) {
			if (!frame(line, "[[:alnum:]_]+"))
				in_aux = 0;
			else if (frame(line, "rcu_test_kasan"))
				test_frame = 1;
		}
		# Suppress only the main trace title in the expected report.
		if (line ~ /^Call [Tt]race:$/ && ++traces == 1)
			next;
		print;
		next;
	}
	if (started && !reports && line ~ /^=+$/) {
		if (separator) {
			print separator;
			printf "%s", before_report;
		}
		separator = $0;
		before_report = "";
		next;
	}
	if (separator) {
		before_report = before_report $0 "\n";
		next;
	}
	print;
}

END {
	if (failed)
		exit 1;
	if (skip_mode) {
		if (skips != 1 || succeeded != 1)
			fail("missing skip message or SUCCESS marker");
	} else if (in_report || started != 1 || completed != 1 || succeeded != 1 || reports != 1)
		fail("missing test markers or truncated KASAN report");
}' < "$1" || exit 1
