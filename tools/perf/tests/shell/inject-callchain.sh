#!/bin/bash
# perf inject to convert DWARF callchains to regular ones
# SPDX-License-Identifier: GPL-2.0

if ! perf check feature -q dwarf; then
    echo "SKIP: DWARF support is not available"
    exit 2
fi

TESTDATA=$(mktemp /tmp/perf-test.XXXXXX)

err=0

cleanup()
{
    trap - EXIT TERM INT
    rm -f ${TESTDATA}*
}

trap_cleanup()
{
	cleanup
	exit 1
}

trap_err()
{
    local SIG=$?
    if (( $? == 139 )); then #SIGSEGV
        err=1
    fi
    echo "Unexpected signal ${SIG} in ${FUNCNAME[1]}"
    cleanup
    exit ${err}
}

trap trap_cleanup EXIT TERM INT
trap trap_err ERR

echo "recording piped data without DWARF callchain"
perf record -F 999 -o - -- perf test -w noploop | cat > ${TESTDATA}.nodwarf

echo "recording data with DWARF callchain"
perf record -F 999 --call-graph dwarf -o "${TESTDATA}" -- perf test -w noploop

echo "recording piped data with DWARF callchain"
perf record -F 999 --call-graph dwarf -o - -- perf test -w noploop | cat > ${TESTDATA}.piped

echo "check --convert-callchain without DWARF data"
# verify that running on non-DWARF data does not produce segfault
perf inject -i "${TESTDATA}.nodwarf" --convert-callchain -o "${TESTDATA}.nodwarf.conv"
cat "${TESTDATA}.nodwarf" | perf inject --convert-callchain -i - -o "${TESTDATA}.nodwarf.conv2"
cat "${TESTDATA}.nodwarf" | perf inject --convert-callchain -i - -o - | cat > ${TESTDATA}.nodwarf.conv3

echo "convert DWARF callchain using perf inject"
perf inject -i "${TESTDATA}" --convert-callchain -o "${TESTDATA}.new"

echo "convert piped DWARF callchain using unpiped perf inject"
perf inject -i "${TESTDATA}.piped" --convert-callchain -o "${TESTDATA}.piped.conv"

echo "convert piped DWARF callchain using piped (input) perf inject"
cat "${TESTDATA}.piped" | perf inject --convert-callchain -i - -o "${TESTDATA}.pipein.conv"

echo "convert piped DWARF callchain using piped (input+output) perf inject"
cat "${TESTDATA}.piped" | perf inject --convert-callchain -i - -o - | cat > ${TESTDATA}.pipeout.conv

# skip reporting/comparing .nodwarf vs .nodwarf.conv

perf report -i "${TESTDATA}" --no-children -q --percent-limit=1 > ${TESTDATA}.out
perf report -i "${TESTDATA}.new" --no-children -q --percent-limit=1 > ${TESTDATA}.new.out

compare () {
    local OUT=$1
    local NEWOUT=$2
    if diff -u "${OUT}" "${NEWOUT}" | grep "^- " | grep -qv "(inlined)"; then
        echo "Found some differences between ${OUT} and ${NEWOUT}"
        diff -u "${OUT}" "${NEWOUT}"
        err=1
    fi
}

echo "compare the (unpiped) both result excluding inlined functions"
compare "${TESTDATA}.out" "${TESTDATA}.new.out"

perf report -i "${TESTDATA}.piped" --no-children -q --percent-limit=1 > ${TESTDATA}.piped.out
perf report -i "${TESTDATA}.piped.conv" --no-children -q --percent-limit=1 > ${TESTDATA}.piped.conv.out
perf report -i "${TESTDATA}.pipein.conv" --no-children -q --percent-limit=1 > ${TESTDATA}.pipein.conv.out
perf report -i "${TESTDATA}.pipeout.conv" --no-children -q --percent-limit=1 > ${TESTDATA}.pipeout.conv.out

echo "compare the (piped) various results excluding inlined functions"
compare "${TESTDATA}.piped.out" "${TESTDATA}.piped.conv.out"
compare "${TESTDATA}.piped.conv.out" "${TESTDATA}.pipein.conv.out"
compare "${TESTDATA}.piped.conv.out" "${TESTDATA}.pipeout.conv.out"

cleanup
exit $err
