# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 Alexandra Hájková
#
# GDB 'ftrace-next' command.

"""Implementation of the GDB 'ftrace-next' command using the GDB Python API."""

import os
from pathlib import Path

import gdb
import uuid


def configure_trace_instance(instance, lwp):
    (instance / "set_ftrace_pid").write_text(f"{lwp}\n")
    (instance / "current_tracer").write_text("function_graph\n")
    (instance / "options/funcgraph-retval").write_text("1\n")


def create_trace_instance():
    tracing = Path("/sys/kernel/tracing/instances")
    instance = tracing / f"gdb-ftrace-{os.getpid()}-{uuid.uuid4().hex}"

    instance.mkdir()
    try:
        (instance / "tracing_on").write_text("0\n")
    except:
        try:
            instance.rmdir()
        except OSError as cleanup_error:
            gdb.write(f"Failed to remove tracefs instance {instance} with {cleanup_error}.\n")
        raise
    return instance


def extract_call(trace, root):
    lines = []
    recording = False

    for line in trace.splitlines():
        if not recording:
            result = parse_return(line)
            if result is not None and not is_nested_return(line):
                name, value = result
                if name == root:
                    return line

            if parse_entry(line) != root:
                continue
            recording = True

        lines.append(line)

        result = parse_return(line)
        if result is not None and is_nested_return(line):
            name, value = result
            if name == root:
                return "\n".join(lines)

    raise ValueError(f"No complete call to {root} found")


def show_return_paths(trace, wanted):
    stack = []

    for line in trace.splitlines():
        entry = parse_entry(line)
        if entry is not None:
            stack.append(entry)
            continue

        result = parse_return(line)
        if result is None:
            continue

        name, value = result
        nested = is_nested_return(line)

        if nested:
            if not stack or stack[-1] != name:
                raise ValueError(f"Unmatched return from {name}")
            path = stack.copy()
            stack.pop()
        else:
            path = stack + [name]

        if value == wanted:
            gdb.write(f"{' -> '.join(path)} returned {value}\n")

    if stack:
        raise ValueError("Trace ended with unfinished calls")


def show_call_error(trace, root):
    call_trace = extract_call(trace, root)
    last_line = call_trace.splitlines()[-1]
    name, value = parse_return(last_line)

    if value >= 0:
        gdb.write(f"{name} returned {value}; no negative return.\n")
        return

    gdb.write(f"{name} returned {value}. Matching return paths:\n")
    show_return_paths(call_trace, value)


def trace_next(instance):
    tracing_on = instance / "tracing_on"

    try:
        tracing_on.write_text("1\n")
        gdb.execute("next")
    finally:
        tracing_on.write_text("0\n")

    return (instance / "trace").read_text()


def is_nested_return(line):
    _, separator, body = line.partition("|")
    return bool(separator) and body.lstrip().startswith("}")


def parse_return(line):
    _, separator, body = line.partition("|")
    if not separator:
        return None

    code, separator, comment = body.partition("/*")
    if not separator:
        return None

    details, separator, _ = comment.partition("*/")
    if not separator:
        return None

    name, separator, value = details.partition("ret=")
    if not separator:
        return None

    name = name.strip()
    if not name:
        name = code.partition("(")[0].strip()

    return name, int(value.strip(), 0)


def parse_entry(line):
    _, separator, body = line.partition("|")
    if not separator:
        return None

    body = body.strip()
    if not body.endswith("() {"):
        return None

    return body[:-4].strip()


def extract_syscall_calls(trace):
    calls = []
    root = None
    lines = []

    for line in trace.splitlines():
        entry = parse_entry(line)

        if root is None:
            result = parse_return(line)
            if result is not None and not is_nested_return(line):
                name, value = result
                if name.startswith("__x64_sys_"):
                    calls.append((name, line))
                    continue
            if entry is None or not entry.startswith("__x64_sys_"):
                continue
            root = entry
            lines = []
        elif entry is not None and entry.startswith("__x64_sys_"):
            raise ValueError("New syscall entry before previous return")

        lines.append(line)

        result = parse_return(line)
        if result is not None and is_nested_return(line):
            name, value = result
            if name == root:
                calls.append((root, "\n".join(lines)))
                root = None

    if root is not None:
        raise ValueError(f"Trace ended before {root} returned")

    return calls


def show_syscall_errors(trace):
    calls = extract_syscall_calls(trace)
    if not calls:
        gdb.write("No complete x86-64 syscall calls found.\n")
        return

    for root, call_trace in calls:
        show_call_error(call_trace, root)


class FtraceNext(gdb.Command):
    """Trace kernel execution while stepping over a source line.

Usage: ftrace-next

Loading:
  With the default installation, load the script in GDB:

    source /usr/local/libexec/ftrace-next/ftrace-next.py

  For a source-tree copy or custom installation, use its actual path.
  Installation into a configured GDB startup directory loads it automatically.

Requires GDB with Python support, the function_graph tracer and its
funcgraph-retval option, and tracefs mounted at /sys/kernel/tracing.

Records selected thread's kernel function calls while executing
GDB's next, then reports syscall return values and call paths
with matching negative returns. 

Setup:
  To have a tracing access without running GDB as root, remount tracefs 
  with the user as its owner:

    sudo mount -o remount,uid="$USER" /sys/kernel/tracing

  To restore root tracefs ownership, if the mount was originally
  owned by root:

    sudo mount -o remount,uid=0 /sys/kernel/tracing

Use:
  Set a breakpoint before the operation you want to investigate and
  continue to it. Use 'info threads' to list threads and 'thread N' to
  select one by its GDB thread number.

  Run 'ftrace-next' to resume execution through GDB's next command while
  recording. A blocking operation may leave next waiting and can be 
  interrupted with Ctrl-C.

Tracing instances created by this command are removed after capture.

The command currently supports local Linux x86-64 debugging. Some kernel trace
formats are not yet supported, and incomplete captures are not reliably
detected.
"""

    def __init__(self):
        super().__init__("ftrace-next", gdb.COMMAND_USER)

    def invoke(self, argument, from_tty):
        self.dont_repeat()

        if argument.strip():
            raise gdb.GdbError("Usage: ftrace-next")

        thread = gdb.selected_thread()
        if thread is None:
            raise gdb.GdbError("Select a live thread first.")

        if not thread.is_stopped():
            raise gdb.GdbError("The selected thread must be stopped.")

        pid, lwp, tid = thread.ptid
        if lwp <= 0:
            raise gdb.GdbError("The selected thread has no Linux LWP ID.")

        try:
            instance = create_trace_instance()
            try: 
                gdb.write(f"Tracing instance: {instance}\n")
                configure_trace_instance(instance, lwp)
                captured_trace = trace_next(instance)
                self.last_trace = captured_trace
            finally:
                try:
                    instance.rmdir()
                except OSError as cleanup_error:
                    gdb.write(f"Failed to remove tracefs instance {instance} with {cleanup_error}.\n")
        except OSError as error:
            raise gdb.GdbError(f"Tracing failed: {error}") from error
        try:
            show_syscall_errors(captured_trace)
        except ValueError as error:
            raise gdb.GdbError(f"Could not analyze syscall trace: {error}") from error


FtraceNext()
