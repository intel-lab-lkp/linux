#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""perfetto.py - Convert perf.data samples to a Perfetto trace and open it in the Perfetto UI

Samples are written as Perfetto StackSample packets, a stable trace format for
callstack samples from any profiler:
https://github.com/google/perfetto/blob/main/protos/perfetto/trace/profiling/stack_sample.proto

The protobuf wire format is simple enough that the few messages needed are
encoded by hand below, which avoids a dependency on the protobuf package and
generated bindings. The field numbers in this file are taken from the .proto
files under protos/perfetto/trace/ in the Perfetto repository and are stable.

Perfetto reads zstd and gzip compressed traces natively, so the trace is
compressed with whichever the Python standard library has (zstd since 3.14).
"""
from __future__ import annotations

import argparse
import html
import gzip
import http
import http.server
import importlib
import io
import os
import pathlib
import sys
import tempfile
import time
import urllib.parse
import uuid
import webbrowser
from collections.abc import Hashable
from dataclasses import dataclass, field
from enum import IntEnum
from types import ModuleType
from typing import IO, Dict, Optional, Tuple, Union

import perf

# zstd in the standard library, available since Python 3.14. Imported by name so
# that the script also type checks with older versions.
try:
    ZSTD: Optional[ModuleType] = importlib.import_module('compression.zstd')
except ImportError:
    ZSTD = None

# Levels that compress traces close to the maximum at a fraction of its cost.
ZSTD_LEVEL = 9
GZIP_LEVEL = 6

# The default trace file name, extended with the compression's file extension.
DEFAULT_OUTPUT = 'perf.pftrace'
COMPRESSION_EXTENSIONS = {'zstd': '.zst', 'gzip': '.gz', 'none': ''}

# What the trace is written to: the output file, or a compressor writing to it.
TraceOutput = Union[IO[bytes], io.BufferedIOBase]

# The only port that the Content Security Policy of ui.perfetto.dev allows
# fetching traces from.
UI_FETCH_PORT = 9001

# How much of the trace to read at a time when serving it.
SERVE_CHUNK_SIZE = 1 << 20

# perf reports these when the sample type lacks PERF_SAMPLE_CPU/TID/TIME.
# The perf module gives the cpu as unsigned, but the pid and tid as signed.
NO_CPU = 0xffffffff
NO_ID = -1
NO_TIME = 0xffffffffffffffff

# Values of the enums in the Perfetto protos used below.


class BuiltinClock(IntEnum):
    """perfetto.protos.BuiltinClock."""
    REALTIME = 1
    MONOTONIC = 3
    MONOTONIC_RAW = 5
    BOOTTIME = 6
    PERF = 10


class SequenceFlags(IntEnum):
    """perfetto.protos.TracePacket.SequenceFlags."""
    SEQ_INCREMENTAL_STATE_CLEARED = 1
    SEQ_NEEDS_INCREMENTAL_STATE = 2


class FrameKind(IntEnum):
    """perfetto.protos.Frame.Kind."""
    KIND_NATIVE = 1
    KIND_KERNEL = 2


class StackSampleMode(IntEnum):
    """perfetto.protos.StackSample.Mode."""
    MODE_USER = 1
    MODE_KERNEL = 2


class StackSampleUnit(IntEnum):
    """perfetto.protos.StackSample.Unit."""
    UNIT_NANOSECONDS = 1
    UNIT_CPU_CYCLES = 2
    UNIT_INSTRUCTIONS = 3
    UNIT_PAGE_FAULTS = 5
    UNIT_CACHE_MISSES = 6
    UNIT_CACHE_REFERENCES = 7
    UNIT_BRANCH_MISSES = 8
    UNIT_COUNT = 9


# Field numbers of the messages in the Perfetto protos used below.


class TraceField(IntEnum):
    """perfetto.protos.Trace."""
    PACKET = 1


class TracePacketField(IntEnum):
    """perfetto.protos.TracePacket."""
    PROCESS_TREE = 2
    CLOCK_SNAPSHOT = 6
    TIMESTAMP = 8
    TRUSTED_PACKET_SEQUENCE_ID = 10
    INTERNED_DATA = 12
    SEQUENCE_FLAGS = 13
    TIMESTAMP_CLOCK_ID = 58
    TRACE_PACKET_DEFAULTS = 59
    STACK_SAMPLE = 135


class TracePacketDefaultsField(IntEnum):
    """perfetto.protos.TracePacketDefaults."""
    TIMESTAMP_CLOCK_ID = 58
    STACK_SAMPLE_DEFAULTS = 100


class ClockSnapshotField(IntEnum):
    """perfetto.protos.ClockSnapshot."""
    CLOCKS = 1
    PRIMARY_TRACE_CLOCK = 2


class ClockField(IntEnum):
    """perfetto.protos.ClockSnapshot.Clock."""
    CLOCK_ID = 1
    TIMESTAMP = 2


class InternedDataField(IntEnum):
    """perfetto.protos.InternedData."""
    FUNCTION_NAMES = 5
    FRAMES = 6
    CALLSTACKS = 7
    MAPPING_PATHS = 17
    MAPPINGS = 19
    STACK_SAMPLE_TASK_CONTEXTS = 48
    STACK_SAMPLE_EXECUTION_CONTEXTS = 49


class InternedStringField(IntEnum):
    """perfetto.protos.InternedString."""
    IID = 1
    STR = 2


class MappingField(IntEnum):
    """perfetto.protos.Mapping."""
    IID = 1
    PATH_STRING_IDS = 7


class FrameField(IntEnum):
    """perfetto.protos.Frame."""
    IID = 1
    FUNCTION_NAME_ID = 2
    MAPPING_ID = 3
    KIND = 7


class CallstackField(IntEnum):
    """perfetto.protos.Callstack."""
    IID = 1
    FRAME_IDS = 2


class TaskContextField(IntEnum):
    """perfetto.protos.StackSample.TaskContext."""
    IID = 1
    PID = 2
    TID = 3


class ExecutionContextField(IntEnum):
    """perfetto.protos.StackSample.ExecutionContext."""
    IID = 1
    CPU = 2
    MODE = 3


class StackSampleField(IntEnum):
    """perfetto.protos.StackSample."""
    TASK_CONTEXT_IID = 2
    EXECUTION_CONTEXT_IID = 4
    CALLSTACK_IID = 6
    PRIMARY_WEIGHT = 11


class StackSampleDefaultsField(IntEnum):
    """perfetto.protos.StackSampleDefaults."""
    SOURCE = 1
    PRIMARY_DESCRIPTOR = 2


class CounterDescriptorField(IntEnum):
    """perfetto.protos.StackSample.CounterDescriptor."""
    NAME = 2
    UNIT = 3


class ProcessTreeField(IntEnum):
    """perfetto.protos.ProcessTree."""
    PROCESSES = 1
    THREADS = 2


class ProcessField(IntEnum):
    """perfetto.protos.ProcessTree.Process."""
    PID = 1
    CMDLINE = 3
    CMDLINE_IS_COMM = 9


class ThreadField(IntEnum):
    """perfetto.protos.ProcessTree.Thread."""
    TID = 1
    NAME = 2
    TGID = 3


# The BuiltinClock of the clockids that perf record -k accepts.
CLOCKID_TO_BUILTIN_CLOCK = {
    time.CLOCK_REALTIME: BuiltinClock.REALTIME,
    time.CLOCK_MONOTONIC: BuiltinClock.MONOTONIC,
    time.CLOCK_MONOTONIC_RAW: BuiltinClock.MONOTONIC_RAW,
    time.CLOCK_BOOTTIME: BuiltinClock.BOOTTIME,
}

# The unit of the sample period of perf events. The period of events that are
# not listed is a plain count of the event.
EVENT_UNITS = {
    'cpu-clock': StackSampleUnit.UNIT_NANOSECONDS,
    'task-clock': StackSampleUnit.UNIT_NANOSECONDS,
    'cycles': StackSampleUnit.UNIT_CPU_CYCLES,
    'cpu-cycles': StackSampleUnit.UNIT_CPU_CYCLES,
    'instructions': StackSampleUnit.UNIT_INSTRUCTIONS,
    'page-faults': StackSampleUnit.UNIT_PAGE_FAULTS,
    'faults': StackSampleUnit.UNIT_PAGE_FAULTS,
    'cache-misses': StackSampleUnit.UNIT_CACHE_MISSES,
    'cache-references': StackSampleUnit.UNIT_CACHE_REFERENCES,
    'branch-misses': StackSampleUnit.UNIT_BRANCH_MISSES,
}


class WireType(IntEnum):
    """The protobuf wire types used below."""
    VARINT = 0
    LEN = 2


# A field's tag is its number shifted above the wire type bits.
WIRE_TYPE_BITS = 3

# A varint stores 7 bits per byte, with the top bit set on all but the last.
VARINT_PAYLOAD_BITS = 7
VARINT_PAYLOAD_MASK = (1 << VARINT_PAYLOAD_BITS) - 1
VARINT_CONTINUATION = 1 << VARINT_PAYLOAD_BITS


def varint(value: int) -> bytes:
    """Encodes a non-negative integer as a protobuf varint."""
    out = bytearray()
    while value > VARINT_PAYLOAD_MASK:
        out.append((value & VARINT_PAYLOAD_MASK) | VARINT_CONTINUATION)
        value >>= VARINT_PAYLOAD_BITS
    out.append(value)
    return bytes(out)


def tag(field_id: int, wire_type: WireType) -> bytes:
    """Encodes the tag that starts a protobuf field."""
    return varint((field_id << WIRE_TYPE_BITS) | wire_type)


def varint_field(field_id: int, value: int) -> bytes:
    """Encodes a protobuf field with the varint wire type."""
    return tag(field_id, WireType.VARINT) + varint(value)


def bytes_field(field_id: int, value: bytes) -> bytes:
    """Encodes a protobuf field with the length-delimited wire type.

    This is the encoding of strings, bytes and nested messages.
    """
    return tag(field_id, WireType.LEN) + varint(len(value)) + value


def string_field(field_id: int, value: str) -> bytes:
    """Encodes a protobuf string field."""
    return bytes_field(field_id, value.encode('utf-8', errors='replace'))


def event_unit(event: str) -> int:
    """Returns the StackSample.Unit of the sample period of a perf event."""
    # Reduce names such as "cpu_core/cycles/ppp" and "cycles:u" to "cycles".
    parts = event.split('/')
    name = parts[1] if len(parts) == 3 else event
    return EVENT_UNITS.get(name.split(':')[0], StackSampleUnit.UNIT_COUNT)


@dataclass
class Sequence:
    """The interning state of a Perfetto packet sequence.

    There is one sequence per perf event so that each is its own stream of
    samples in Perfetto. Messages that repeat between samples are written once
    in the InternedData of the first packet that needs them and are referred to
    by their interning id (iid) afterwards.
    """
    seq_id: int
    # The iids of the interned messages of each InternedData field.
    iids: Dict[int, Dict[Hashable, int]] = field(default_factory=dict)
    # InternedData that no packet has carried yet.
    pending: bytearray = field(default_factory=bytearray)

    def _intern(self, field_id: int, key: Hashable) -> Tuple[int, bool]:
        """Returns the iid of key in an InternedData field and if it is new."""
        table = self.iids.setdefault(field_id, {})
        iid = table.get(key)
        if iid is not None:
            return iid, False
        iid = len(table) + 1
        table[key] = iid
        return iid, True

    def _add(self, field_id: int, message: bytes) -> None:
        """Queues an interned message for the next packet."""
        self.pending += bytes_field(field_id, message)

    def _string(self, field_id: int, value: str) -> int:
        """Interns an InternedString."""
        iid, new = self._intern(field_id, value)
        if new:
            self._add(field_id, varint_field(InternedStringField.IID, iid) +
                      string_field(InternedStringField.STR, value))
        return iid

    def _mapping(self, dso: str, kernel: Optional[bool]) -> int:
        """Interns a Mapping, the Perfetto equivalent of a DSO."""
        # Perfetto knows the kernel image by the path "/kernel".
        path = 'kernel' if kernel and dso == '[kernel.kallsyms]' else dso
        iid, new = self._intern(InternedDataField.MAPPINGS, path)
        if new:
            path_iid = self._string(InternedDataField.MAPPING_PATHS, path)
            self._add(InternedDataField.MAPPINGS,
                      varint_field(MappingField.IID, iid) +
                      varint_field(MappingField.PATH_STRING_IDS, path_iid))
        return iid

    def frame(self, symbol: str, dso: str, kernel: Optional[bool]) -> int:
        """Interns a Frame. kernel is None if it is not known."""
        iid, new = self._intern(InternedDataField.FRAMES, (symbol, dso, kernel))
        if new:
            name_iid = self._string(InternedDataField.FUNCTION_NAMES, symbol)
            frame = (varint_field(FrameField.IID, iid) +
                     varint_field(FrameField.FUNCTION_NAME_ID, name_iid) +
                     varint_field(FrameField.MAPPING_ID, self._mapping(dso, kernel)))
            if kernel is not None:
                kind = FrameKind.KIND_KERNEL if kernel else FrameKind.KIND_NATIVE
                frame += varint_field(FrameField.KIND, kind)
            self._add(InternedDataField.FRAMES, frame)
        return iid

    def callstack(self, frame_iids: Tuple[int, ...]) -> int:
        """Interns a Callstack of Frame iids, outermost frame first."""
        iid, new = self._intern(InternedDataField.CALLSTACKS, frame_iids)
        if new:
            callstack = varint_field(CallstackField.IID, iid) + b''.join(
                varint_field(CallstackField.FRAME_IDS, frame_iid) for frame_iid in frame_iids)
            self._add(InternedDataField.CALLSTACKS, callstack)
        return iid

    def task(self, pid: int, tid: int) -> int:
        """Interns a StackSample.TaskContext."""
        iid, new = self._intern(InternedDataField.STACK_SAMPLE_TASK_CONTEXTS, (pid, tid))
        if new:
            self._add(InternedDataField.STACK_SAMPLE_TASK_CONTEXTS,
                      varint_field(TaskContextField.IID, iid) +
                      varint_field(TaskContextField.PID, pid) +
                      varint_field(TaskContextField.TID, tid))
        return iid

    def exec(self, cpu: Optional[int], mode: Optional[StackSampleMode]) -> int:
        """Interns a StackSample.ExecutionContext."""
        field_id = InternedDataField.STACK_SAMPLE_EXECUTION_CONTEXTS
        iid, new = self._intern(field_id, (cpu, mode))
        if new:
            context = varint_field(ExecutionContextField.IID, iid)
            if cpu is not None:
                context += varint_field(ExecutionContextField.CPU, cpu)
            if mode is not None:
                context += varint_field(ExecutionContextField.MODE, mode)
            self._add(field_id, context)
        return iid


class PerfettoWriter:
    """Writes perf samples to a Perfetto trace file."""

    def __init__(self, out: TraceOutput) -> None:
        self.out = out
        self.session: Optional[perf.session] = None
        self.sequences: Dict[str, Sequence] = {}
        # The pid and comm of each tid. Processes are the entries with tid == pid.
        self.threads: Dict[int, Tuple[int, str]] = {}
        # The BuiltinClock of sample times and the time of the first sample.
        self.clock: Optional[Tuple[int, int]] = None
        self.nr_samples = 0
        self.nr_skipped = 0

    def _write_packet(self, packet: bytes) -> None:
        """Writes a TracePacket. A trace is a stream of Trace.packet fields."""
        self.out.write(bytes_field(TraceField.PACKET, packet))

    def _write_clock(self, first_time: int) -> Tuple[int, int]:
        """Declares the clock of sample times as the clock of the trace."""
        assert self.session is not None
        clockid = self.session.clockid
        clock = BuiltinClock.PERF
        if clockid is not None:
            clock = CLOCKID_TO_BUILTIN_CLOCK.get(clockid, BuiltinClock.PERF)
        # Perfetto drops packets that are in a clock that no ClockSnapshot
        # relates to the trace clock, so make the sample clock the trace clock.
        snapshot = (bytes_field(ClockSnapshotField.CLOCKS,
                                varint_field(ClockField.CLOCK_ID, clock) +
                                varint_field(ClockField.TIMESTAMP, first_time)) +
                    varint_field(ClockSnapshotField.PRIMARY_TRACE_CLOCK, clock))
        self._write_packet(bytes_field(TracePacketField.CLOCK_SNAPSHOT, snapshot))
        return clock, first_time

    def _sequence(self, event: str, first_time: int) -> Sequence:
        """Returns the sequence of a perf event, starting it if it is new."""
        seq = self.sequences.get(event)
        if seq is None:
            seq = Sequence(seq_id=len(self.sequences) + 1)
            self.sequences[event] = seq
            if self.clock is None:
                self.clock = self._write_clock(first_time)
            descriptor = (string_field(CounterDescriptorField.NAME, event) +
                          varint_field(CounterDescriptorField.UNIT, event_unit(event)))
            sample_defaults = (
                string_field(StackSampleDefaultsField.SOURCE, 'linux.perf') +
                bytes_field(StackSampleDefaultsField.PRIMARY_DESCRIPTOR, descriptor))
            defaults = (
                varint_field(TracePacketDefaultsField.TIMESTAMP_CLOCK_ID, self.clock[0]) +
                bytes_field(TracePacketDefaultsField.STACK_SAMPLE_DEFAULTS, sample_defaults))
            self._write_packet(
                varint_field(TracePacketField.TRUSTED_PACKET_SEQUENCE_ID, seq.seq_id) +
                varint_field(TracePacketField.SEQUENCE_FLAGS,
                             SequenceFlags.SEQ_INCREMENTAL_STATE_CLEARED) +
                bytes_field(TracePacketField.TRACE_PACKET_DEFAULTS, defaults))
        return seq

    def _update_names(self, pid: int, tid: int) -> None:
        """Records the latest comm of the sampled thread and its process."""
        assert self.session is not None
        for task in (tid,) if tid == pid else (tid, pid):
            thread = self.session.find_thread(pid, task)
            comm = thread.comm() if thread is not None else None
            if comm is not None:
                self.threads[task] = (pid, comm)

    def process_sample(self, sample: perf.sample_event) -> None:
        """Writes a perf sample as a StackSample packet."""
        if sample.sample_time == NO_TIME:
            self.nr_skipped += 1
            return
        self.nr_samples += 1
        event = str(sample.evsel)
        if event.startswith('evsel(') and event.endswith(')'):
            event = event[len('evsel('):-1]
        seq = self._sequence(event, sample.sample_time)

        stack_sample = b''
        pid, tid = sample.sample_pid, sample.sample_tid
        if NO_ID not in (pid, tid):
            self._update_names(pid, tid)
            stack_sample += varint_field(StackSampleField.TASK_CONTEXT_IID, seq.task(pid, tid))

        # perf callchains are innermost frame first, Perfetto's are the reverse.
        leaf_kernel: Optional[bool] = None
        callchain = sample.callchain
        if callchain is not None and len(callchain) > 0:
            leaf_kernel = callchain[0].is_kernel
            frames = tuple(
                seq.frame(node.symbol or '[unknown]', node.dso or '[unknown]', node.is_kernel)
                for node in reversed([callchain[i] for i in range(len(callchain))]))
        else:
            frames = (seq.frame(sample.symbol or '[unknown]',
                                sample.dso or '[unknown]', None),)

        cpu = sample.sample_cpu if sample.sample_cpu != NO_CPU else None
        mode: Optional[StackSampleMode] = None
        if leaf_kernel is not None:
            mode = StackSampleMode.MODE_KERNEL if leaf_kernel else StackSampleMode.MODE_USER
        if cpu is not None or mode is not None:
            stack_sample += varint_field(StackSampleField.EXECUTION_CONTEXT_IID,
                                         seq.exec(cpu, mode))

        stack_sample += varint_field(StackSampleField.CALLSTACK_IID, seq.callstack(frames))
        stack_sample += varint_field(StackSampleField.PRIMARY_WEIGHT, sample.sample_period)

        packet = (varint_field(TracePacketField.TIMESTAMP, sample.sample_time) +
                  varint_field(TracePacketField.TRUSTED_PACKET_SEQUENCE_ID, seq.seq_id))
        if seq.pending:
            packet += bytes_field(TracePacketField.INTERNED_DATA, bytes(seq.pending))
            seq.pending.clear()
        packet += varint_field(TracePacketField.SEQUENCE_FLAGS,
                               SequenceFlags.SEQ_NEEDS_INCREMENTAL_STATE)
        packet += bytes_field(TracePacketField.STACK_SAMPLE, stack_sample)
        self._write_packet(packet)

    def finish(self) -> None:
        """Writes the names of all sampled processes and threads."""
        if self.clock is None:
            return
        tree = bytearray()
        for tid, (pid, comm) in self.threads.items():
            if tid == pid:
                tree += bytes_field(ProcessTreeField.PROCESSES,
                                    varint_field(ProcessField.PID, pid) +
                                    string_field(ProcessField.CMDLINE, comm) +
                                    varint_field(ProcessField.CMDLINE_IS_COMM, True))
            tree += bytes_field(ProcessTreeField.THREADS,
                                varint_field(ThreadField.TID, tid) +
                                string_field(ThreadField.NAME, comm) +
                                varint_field(ThreadField.TGID, pid))
        # The names apply to the whole trace, so timestamp them with its start.
        clock, first_time = self.clock
        self._write_packet(bytes_field(TracePacketField.PROCESS_TREE, bytes(tree)) +
                           varint_field(TracePacketField.TIMESTAMP, first_time) +
                           varint_field(TracePacketField.TIMESTAMP_CLOCK_ID, clock))


def open_output(raw: IO[bytes], compression: str) -> TraceOutput:
    """Returns a file that compresses what is written to it into raw."""
    if compression == 'zstd':
        assert ZSTD is not None
        out: io.BufferedIOBase = ZSTD.ZstdFile(raw, mode='wb', level=ZSTD_LEVEL)
        return out
    if compression == 'gzip':
        # No file name or time in the header, so the output is reproducible.
        return gzip.GzipFile(filename='', mode='wb', fileobj=raw,
                             compresslevel=GZIP_LEVEL, mtime=0)
    return raw


def convert(input_path: str, raw: IO[bytes], compression: str) -> Tuple[int, int]:
    """Converts a perf.data file to a Perfetto trace written to raw.

    Returns the number of samples written and the number skipped."""
    out = open_output(raw, compression)
    try:
        writer = PerfettoWriter(out)
        session = perf.session(perf.data(input_path), sample=writer.process_sample)
        writer.session = session
        try:
            session.process_events()
            writer.finish()
        finally:
            # Break the reference cycle through the bound method callback.
            writer.session = None
    finally:
        if out is not raw:
            # Flushes the compressor, without closing raw.
            out.close()
    return writer.nr_samples, writer.nr_skipped


class TraceServer(http.server.HTTPServer):
    """A HTTP server that serves a single trace file to the Perfetto UI."""

    def __init__(self, trace: IO[bytes], trace_name: str, origin: str) -> None:
        super().__init__(('127.0.0.1', UI_FETCH_PORT), TraceRequestHandler)
        self.trace = trace
        # A random path, so that only the browser it is given to can fetch the trace.
        self.trace_url_path = f'/{uuid.uuid4().hex}/' + urllib.parse.quote(trace_name)
        self.origin = origin
        self.served = False


class TraceRequestHandler(http.server.BaseHTTPRequestHandler):
    """Serves the trace of a TraceServer and nothing else."""
    server: TraceServer
    # Seconds a connection may stall, so that it cannot block the UI's fetch.
    timeout = 10

    def do_GET(self) -> None:  # pylint: disable=invalid-name
        """Serves the trace file if that is what was requested."""
        if self.path != self.server.trace_url_path:
            self.send_error(http.HTTPStatus.NOT_FOUND)
            return
        trace = self.server.trace
        trace.seek(0)
        self.send_response(http.HTTPStatus.OK)
        self.send_header('Content-Type', 'application/octet-stream')
        self.send_header('Content-Length', str(os.fstat(trace.fileno()).st_size))
        self.send_header('Access-Control-Allow-Origin', self.server.origin)
        self.send_header('Cache-Control', 'no-cache')
        self.end_headers()
        while chunk := trace.read(SERVE_CHUNK_SIZE):
            self.wfile.write(chunk)
        self.server.served = True

    def log_message(self, format: str, *args: object) -> None:  # pylint: disable=redefined-builtin
        """Silences the per request logging of the base class."""


def open_in_ui(trace: IO[bytes], trace_path: str, origin: str) -> None:
    """Serves the trace on localhost until the Perfetto UI has fetched it."""
    TraceServer.allow_reuse_address = True
    with TraceServer(trace, os.path.basename(trace_path), origin) as server:
        trace_url = f'http://127.0.0.1:{UI_FETCH_PORT}{server.trace_url_path}'
        url = f'{origin}/#!/?url={urllib.parse.quote(trace_url, safe="")}'
        # Open the URL through a page only we can read, as other users can read
        # the browser's command line. The page is next to the trace rather than
        # in /tmp, which sandboxed browsers such as snap Firefox cannot read.
        with tempfile.TemporaryDirectory(prefix='perfetto-',
                                         dir=os.path.dirname(os.path.abspath(trace_path))) as tmp:
            launch_path = os.path.join(tmp, 'launch.html')
            with open(launch_path, 'w', encoding='utf-8') as launch:
                launch.write('<!DOCTYPE html><meta http-equiv="refresh" '
                             f'content="0;url={html.escape(url)}">')
            if not webbrowser.open(pathlib.Path(launch_path).as_uri()):
                print('No web browser found. If this machine is remote, forward the port with\n'
                      f'  ssh -L {UI_FETCH_PORT}:127.0.0.1:{UI_FETCH_PORT} <this machine>')
            print(f'Waiting for the Perfetto UI to fetch the trace, open:\n  {url}')
            while not server.served:
                server.handle_request()


def write_trace(args: argparse.Namespace, trace: IO[bytes],
                tmp_path: str, compression: str) -> bool:
    """Converts the input to trace and renames it from tmp_path to the output.

    Returns whether that succeeded."""
    try:
        nr_samples, nr_skipped = convert(args.input, trace, compression)
    except (OSError, TypeError, ValueError) as err:
        # The perf module reports events it cannot handle as TypeError or ValueError.
        print(f'Failed to convert {args.input}: {err}', file=sys.stderr)
        return False
    if nr_skipped:
        print(f'Skipped {nr_skipped} samples without a time, record with -T', file=sys.stderr)
    if nr_samples == 0:
        print(f'No samples in {args.input}', file=sys.stderr)
        return False
    try:
        os.replace(tmp_path, args.output)
    except OSError as err:
        print(f'Failed to write {args.output}: {err}', file=sys.stderr)
        return False
    print(f'Wrote {nr_samples} samples to {args.output}')
    return True


def main() -> int:
    """Converts perf.data to a Perfetto trace and opens it in the Perfetto UI."""
    parser = argparse.ArgumentParser(
        description='Convert perf.data to a Perfetto trace and open it in the Perfetto UI')
    parser.add_argument('-i', '--input', default='perf.data',
                        help='perf.data file to read (default: perf.data)')
    parser.add_argument('-o', '--output',
                        help=f'Perfetto trace file to write (default: {DEFAULT_OUTPUT} '
                        'with the extension of the compression)')
    parser.add_argument('-c', '--compression', default='auto',
                        choices=['auto', *COMPRESSION_EXTENSIONS],
                        help='compression of the trace; auto is zstd if Python has it '
                        '(3.14 or later), else gzip (default: auto)')
    parser.add_argument('-n', '--no-open', action='store_true',
                        help='only write the trace, do not open it in the Perfetto UI')
    parser.add_argument('--origin', default='https://ui.perfetto.dev',
                        help='Perfetto UI to open the trace in (default: https://ui.perfetto.dev)')
    args = parser.parse_args()

    compression = args.compression
    if compression == 'auto':
        compression = 'zstd' if ZSTD is not None else 'gzip'
    elif compression == 'zstd' and ZSTD is None:
        print('zstd compression needs Python 3.14 or later, use --compression gzip',
              file=sys.stderr)
        return 1
    if args.output is None:
        args.output = DEFAULT_OUTPUT + COMPRESSION_EXTENSIONS[compression]

    # Convert to a temporary file next to the output, which replaces the output
    # only once the conversion has succeeded. Like perf.data, only its owner can
    # read it.
    try:
        fd, tmp_path = tempfile.mkstemp(prefix='.perfetto-',
                                        dir=os.path.dirname(os.path.abspath(args.output)))
    except OSError as err:
        print(f'Failed to write {args.output}: {err}', file=sys.stderr)
        return 1
    with open(fd, 'w+b') as trace:
        written = False
        try:
            written = write_trace(args, trace, tmp_path, compression)
        finally:
            if not written:
                os.unlink(tmp_path)
        if not written:
            return 1
        if not args.no_open:
            try:
                open_in_ui(trace, args.output, args.origin.rstrip('/'))
            except OSError as err:
                print(f'Failed to serve the trace on port {UI_FETCH_PORT}: {err}',
                      file=sys.stderr)
                return 1
            except KeyboardInterrupt:
                print()
    return 0


if __name__ == '__main__':
    sys.exit(main())
