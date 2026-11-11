#!/usr/bin/env python3
# SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
"""Convert directories of JSON events to C code."""
import argparse
import csv
import difflib
import json
import metric
import os
import sys
from typing import (Any, Callable, Dict, List, Optional, Sequence, Set, Tuple)
import collections

# Global command line arguments.
_args: Optional[argparse.Namespace] = None
# List of regular event tables.
_event_tables: list[str] = []
# List of event tables generated from "/sys" directories.
_sys_event_tables: list[str] = []
# List of regular metric tables.
_metric_tables: list[str] = []
# List of metric tables generated from "/sys" directories.
_sys_metric_tables: list[str] = []
# Mapping between sys event table names and sys metric table names.
_sys_event_table_to_metric_table_mapping: Dict[str, str] = {}
# Map from an event name to an architecture standard
# JsonEvent. Architecture standard events are in json files in the top
# f'{_args.starting_dir}/{_args.arch}' directory.
_arch_std_events: Dict[str, "JsonEvent"] = {}
# Events to write out when the table is closed
_pending_events: list["JsonEvent"] = []
# Name of events table to be written out
_pending_events_tblname: Optional[str] = None
# Metrics to write out when the table is closed
_pending_metrics: list["JsonEvent"] = []
# Name of metrics table to be written out
_pending_metrics_tblname: Optional[str] = None
# Global BigCString shared by all structures.
_bcs: "BigCString"
# Map from the name of a metric group to a description of the group.
_metricgroups: Dict[str, str] = {}
# Order specific JsonEvent attributes will be visited.
_json_event_attributes = [
    # cmp_sevent related attributes.
    'name', 'topic', 'desc',
    # Seems useful, put it early.
    'event',
    # Short things in alphabetical order.
    'compat', 'deprecated', 'perpkg', 'unit',
    # Retirement latency specific to Intel granite rapids currently.
    'retirement_latency_mean', 'retirement_latency_min',
    'retirement_latency_max',
    # Longer things (the last won't be iterated over during decompress).
    'long_desc'
]

# Attributes that are in pmu_metric rather than pmu_event.
_json_metric_attributes = [
    'metric_name', 'metric_group', 'metric_expr', 'metric_threshold',
    'desc', 'long_desc', 'unit', 'compat', 'metricgroup_no_group',
    'default_metricgroup_name', 'aggr_mode', 'event_grouping',
    'default_show_events'
]
# Attributes that are bools or enum int values, encoded as '0', '1',...
_json_enum_attributes = ['aggr_mode', 'deprecated', 'event_grouping', 'perpkg',
                         'default_show_events']

def file_name_to_table_name(prefix: str, parents: Sequence[str],
                            dirname: str) -> str:
  """Generate a C table name from directory names."""
  tblname = prefix
  for p in parents:
    tblname += '_' + p
  tblname += '_' + dirname
  return tblname.replace('-', '_')


def c_len(s: str) -> int:
  """Return the length of s a C string

  This doesn't handle all escape characters properly. It first assumes
  all \\ are for escaping, it then adjusts as it will have over counted
  \\. The code uses \000 rather than \0 as a terminator as an adjacent
  number would be folded into a string of \0 (ie. "\0" + "5" doesn't
  equal a terminator followed by the number 5 but the escape of
  \05). The code adjusts for \000 but not properly for all octal, hex
  or unicode values.
  """
  try:
    utf = s.encode(encoding='utf-8',errors='strict')
  except:
    print(f'broken string {s}')
    raise
  return len(utf) - utf.count(b'\\') + utf.count(b'\\\\') - (utf.count(b'\\000') * 2)

class BigCString:
  """A class to hold many strings concatenated together.

  Generating a large number of stand-alone C strings creates a large
  number of relocations in position independent code. The BigCString
  is a helper for this case. It builds a single string which within it
  are all the other C strings (to avoid memory issues the string
  itself is held as a list of strings). The offsets within the big
  string are recorded and when stored to disk these don't need
  relocation. To reduce the size of the string further, identical
  strings are merged. If a longer string ends-with the same value as a
  shorter string, these entries are also merged.
  """
  strings: Set[str]
  big_string: Sequence[str]
  offsets: Dict[str, int]
  insert_number: int
  insert_point: Dict[str, int]
  metrics: Set[str]

  def __init__(self):
    self.strings = set()
    self.insert_number = 0
    self.insert_point = {}
    self.metrics = set()

  def add(self, s: str, is_metric: bool) -> None:
    """Called to add to the big string."""
    if s not in self.strings:
      self.strings.add(s)
      self.insert_point[s] = self.insert_number
      self.insert_number += 1
      if is_metric:
        self.metrics.add(s)

  def compute(self) -> None:
    """Called once all strings are added to compute the string and offsets."""

    folded_strings = {}
    # Determine if two strings can be folded, ie. let 1 string use the
    # end of another. First reverse all strings and sort them.
    sorted_reversed_strings = sorted([x[::-1] for x in self.strings])

    # Strings 'xyz' and 'yz' will now be [ 'zy', 'zyx' ]. Scan forward
    # for each string to see if there is a better candidate to fold it
    # into, in the example rather than using 'yz' we can use'xyz' at
    # an offset of 1. We record which string can be folded into which
    # in folded_strings, we don't need to record the offset as it is
    # trivially computed from the string lengths.
    for pos,s in enumerate(sorted_reversed_strings):
      best_pos = pos
      for check_pos in range(pos + 1, len(sorted_reversed_strings)):
        if sorted_reversed_strings[check_pos].startswith(s):
          best_pos = check_pos
        else:
          break
      if pos != best_pos:
        folded_strings[s[::-1]] = sorted_reversed_strings[best_pos][::-1]

    # Compute reverse mappings for debugging.
    fold_into_strings = collections.defaultdict(set)
    for key, val in folded_strings.items():
      if key != val:
        fold_into_strings[val].add(key)

    # big_string_offset is the current location within the C string
    # being appended to - comments, etc. don't count. big_string is
    # the string contents represented as a list. Strings are immutable
    # in Python and so appending to one causes memory issues, while
    # lists are mutable.
    big_string_offset = 0
    self.big_string = []
    self.offsets = {}

    def string_cmp_key(s: str) -> Tuple[bool, int, str]:
      return (s in self.metrics, self.insert_point[s], s)

    # Emit all strings that aren't folded in a sorted manner.
    for s in sorted(self.strings, key=string_cmp_key):
      if s not in folded_strings:
        self.offsets[s] = big_string_offset
        self.big_string.append(f'/* offset={big_string_offset} */\n"')
        self.big_string.append(s)
        self.big_string.append('"')
        if s in fold_into_strings:
          self.big_string.append(' /* also: ' + ', '.join(fold_into_strings[s]) + ' */')
        self.big_string.append('\n')
        big_string_offset += c_len(s)
        continue

    # Compute the offsets of the folded strings.
    for s in folded_strings.keys():
      assert s not in self.offsets
      folded_s = folded_strings[s]
      self.offsets[s] = self.offsets[folded_s] + c_len(folded_s) - c_len(s)

_bcs = BigCString()

# Names that some object in this process has been asked for.  Used only to
# find the spelling an unread name was meant to be.  The set is per process
# and the workers of the pool never share it, so a name is in it once some
# object in the same worker has been built; every object asks for the same
# names, so they are there before the first object is reported, but a read
# that moved behind a condition would make a report depend on which worker
# happened to build which file.
_read_keys: Set[str] = set()

# Unread name -> the names it could be a misspelling of, or () for none.  A table
# repeats the same few names tens of thousands of times, and the name that
# misses is the common case (Counter, many thousands of objects), so the
# misses are kept too; _mark empties the cache when a name is read for the
# first time, so a hint computed while _read_keys was still growing cannot
# stick.
_hints: Dict[str, Tuple[str, ...]] = {}

# Whether the objects are wrapped at all.  Only the check reads what the
# tracking records, so a build does not wrap anything.  Set in
# main() and, because the workers may be fresh interpreters, passed to them
# through _init_worker() rather than read from _args there.
_track: bool = False


class _JsonObject(dict):
  """A JSON object that remembers which of its keys were looked at.

  jevents.py picks the fields it wants out of each object by name and
  ignores the rest, so a key it never names - a misspelled
  "BriefDescript6ion", say - is dropped without a word and the event
  silently loses its description.  Handing the parsed object to this
  class and asking it afterwards which keys were never looked at makes
  the misspelling visible.  Only get(), [] and 'in' are tracked: a read
  through items(), values() or pop() would not be, so a new read of a
  field belongs in one of the three.  The alternative, a list of the key names
  jevents.py reads, would be a second copy of the code below that goes
  stale the first time someone adds a field.
  """

  def __init__(self, jd: dict):
    super().__init__(jd)
    # dict.keys() rather than the object itself: iterating the object would
    # go through __iter__, should that ever be hooked below.
    self.unread: Set[str] = set(dict.keys(jd))

  def _mark(self, key: str) -> None:
    self.unread.discard(key)
    if key not in _read_keys:
      _read_keys.add(key)
      _hints.clear()

  def get(self, key: Any, default: Any = None) -> Any:
    self._mark(key)
    return dict.get(self, key, default)

  def __getitem__(self, key: Any) -> Any:
    self._mark(key)
    return dict.__getitem__(self, key)

  def __contains__(self, key: object) -> bool:
    if isinstance(key, str):
      self._mark(key)
    return dict.__contains__(self, key)


class JsonEvent:
  """Representation of an event loaded from a json file dictionary."""

  def __init__(self, jd: dict):
    """Constructor passed the dictionary of parsed json values."""
    if _track:
      jd = _JsonObject(jd)

    def llx(x: int) -> str:
      """Convert an int to a string similar to a printf modifier of %#llx."""
      return str(x) if x >= 0 and x < 10 else hex(x)

    def fixdesc(s: Optional[str]) -> Optional[str]:
      """Fix formatting issue for the desc string."""
      if s is None:
        return None
      return s.removesuffix('.  ').removesuffix('. ').removesuffix('.').replace(
          '\n', '\\n').replace('\"', '\\"').replace('\r', '\\r')

    def convert_aggr_mode(aggr_mode: Optional[str]) -> Optional[str]:
      """Returns the aggr_mode_class enum value associated with the JSON string."""
      if not aggr_mode:
        return None
      aggr_mode_to_enum = {
          'PerChip': '1',
          'PerCore': '2',
      }
      return aggr_mode_to_enum[aggr_mode]

    def convert_metric_constraint(metric_constraint: Optional[str]) -> Optional[str]:
      """Returns the metric_event_groups enum value associated with the JSON string."""
      if not metric_constraint:
        return None
      metric_constraint_to_enum = {
          'NO_GROUP_EVENTS': '1',
          'NO_GROUP_EVENTS_NMI': '2',
          'NO_NMI_WATCHDOG': '2',
          'NO_GROUP_EVENTS_SMT': '3',
          'NO_THRESHOLD_AND_NMI': '4',
      }
      return metric_constraint_to_enum[metric_constraint]

    def lookup_msr(num: Optional[str]) -> Optional[str]:
      """Converts the msr number, or first in a list to the appropriate event field."""
      if not num:
        return None
      msrmap = {
          0x3F6: 'ldlat=',
          0x1A6: 'offcore_rsp=',
          0x1A7: 'offcore_rsp=',
          0x3E0: 'offmodule_rsp=',
          0x3E1: 'offmodule_rsp=',
          0x3E2: 'offmodule_rsp=',
          0x3E3: 'offmodule_rsp=',
          0x3F7: 'frontend=',
      }
      return msrmap[int(num.split(',', 1)[0], 0)]

    def real_event(name: Optional[str], event: Optional[str]) -> Optional[str]:
      """Convert well known event names to an event string otherwise use the event argument."""
      fixed = {
          'inst_retired.any': 'event=0xc0,period=2000003',
          'inst_retired.any_p': 'event=0xc0,period=2000003',
          'cpu_clk_unhalted.ref': 'event=0x0,umask=0x03,period=2000003',
          'cpu_clk_unhalted.thread': 'event=0x3c,period=2000003',
          'cpu_clk_unhalted.core': 'event=0x3c,period=2000003',
          'cpu_clk_unhalted.thread_any': 'event=0x3c,any=1,period=2000003',
      }
      if not name:
        return None
      if name.lower() in fixed:
        return fixed[name.lower()]
      return event

    def unit_to_pmu(unit: Optional[str]) -> str:
      """Convert a JSON Unit to Linux PMU name."""
      if not unit:
        return 'default_core'
      # Comment brought over from jevents.c:
      # it's not realistic to keep adding these, we need something more scalable ...
      table = {
          'CBO': 'uncore_cbox',
          'QPI LL': 'uncore_qpi',
          'SBO': 'uncore_sbox',
          'iMPH-U': 'uncore_arb',
          'CPU-M-CF': 'cpum_cf',
          'CPU-M-SF': 'cpum_sf',
          'PAI-CRYPTO' : 'pai_crypto',
          'PAI-EXT' : 'pai_ext',
          'UPI LL': 'uncore_upi',
          'hisi_sicl,cpa': 'hisi_sicl,cpa',
          'hisi_sccl,ddrc': 'hisi_sccl,ddrc',
          'hisi_sccl,hha': 'hisi_sccl,hha',
          'hisi_sccl,l3c': 'hisi_sccl,l3c',
          'imx8_ddr': 'imx8_ddr',
          'imx9_ddr': 'imx9_ddr',
          'L3PMC': 'amd_l3',
          'DFPMC': 'amd_df',
          'UMCPMC': 'amd_umc',
          'cpu_core': 'cpu_core',
          'cpu_atom': 'cpu_atom',
          'ali_drw': 'ali_drw',
          'arm_cmn': 'arm_cmn',
          'software': 'software',
          'tool': 'tool',
      }
      return table[unit] if unit in table else f'uncore_{unit.lower()}'

    def is_zero(val: str) -> bool:
      try:
        if val.startswith('0x'):
          return int(val, 16) == 0
        else:
          return int(val) == 0
      except ValueError:
        return False

    def canonicalize_value(val: str) -> str:
      try:
        if val.startswith('0x'):
          return llx(int(val, 16))
        return str(int(val))
      except ValueError:
        return val

    eventcode = 0
    if 'EventCode' in jd:
      eventcode = int(jd['EventCode'].split(',', 1)[0], 0)
    if 'ExtSel' in jd:
      eventcode |= int(jd['ExtSel']) << 8
    configcode = int(jd['ConfigCode'], 0) if 'ConfigCode' in jd else None
    eventidcode = int(jd['EventidCode'], 0) if 'EventidCode' in jd else None
    legacy_hw_config = int(jd['LegacyConfigCode'], 0) if 'LegacyConfigCode' in jd else None
    legacy_cache_config = int(jd['LegacyCacheCode'], 0) if 'LegacyCacheCode' in jd else None
    self.name = jd['EventName'].lower() if 'EventName' in jd else None
    self.topic = ''
    self.compat = jd.get('Compat')
    self.desc = fixdesc(jd.get('BriefDescription'))
    self.long_desc = fixdesc(jd.get('PublicDescription'))
    precise = jd.get('PEBS')
    msr = lookup_msr(jd.get('MSRIndex'))
    msrval = jd.get('MSRValue')
    extra_desc = ''
    if 'Data_LA' in jd:
      extra_desc += '  Supports address when precise'
      if 'Errata' in jd:
        extra_desc += '.'
    if 'Errata' in jd:
      extra_desc += '  Spec update: ' + jd['Errata']
    self.pmu = unit_to_pmu(jd.get('Unit'))
    filter = jd.get('Filter')
    self.unit = jd.get('ScaleUnit')
    self.perpkg = jd.get('PerPkg')
    self.aggr_mode = convert_aggr_mode(jd.get('AggregationMode'))
    self.deprecated = jd.get('Deprecated')
    self.retirement_latency_mean = jd.get('RetirementLatencyMean')
    self.retirement_latency_min = jd.get('RetirementLatencyMin')
    self.retirement_latency_max = jd.get('RetirementLatencyMax')
    self.metric_name = jd.get('MetricName')
    self.metric_group = jd.get('MetricGroup')
    self.metricgroup_no_group = jd.get('MetricgroupNoGroup')
    self.default_metricgroup_name = jd.get('DefaultMetricgroupName')
    self.event_grouping = convert_metric_constraint(jd.get('MetricConstraint'))
    self.default_show_events = jd.get('DefaultShowEvents')
    self.metric_expr = None
    if 'MetricExpr' in jd:
      self.metric_expr = metric.ParsePerfJson(jd['MetricExpr']).Simplify()
    # Note, the metric formula for the threshold isn't parsed as the &
    # and > have incorrect precedence.
    self.metric_threshold = jd.get('MetricThreshold')

    arch_std = jd.get('ArchStdEvent')
    if precise and self.desc and '(Precise Event)' not in self.desc:
      extra_desc += ' (Must be precise)' if precise == '2' else (' (Precise '
                                                                 'event)')
    self.event: Optional[str] = None
    event: Optional[str] = None
    if configcode is not None:
      event = f'config={llx(configcode)}'
    elif eventidcode is not None:
      event = f'eventid={llx(eventidcode)}'
    elif legacy_hw_config is not None:
      event = f'legacy-hardware-config={llx(legacy_hw_config)}'
    elif legacy_cache_config is not None:
      event = f'legacy-cache-config={llx(legacy_cache_config)}'
    else:
      event = f'event={llx(eventcode)}'
    event_fields = [
        ('AnyThread', 'any='),
        ('PortMask', 'ch_mask='),
        ('CounterMask', 'cmask='),
        ('EdgeDetect', 'edge='),
        ('FCMask', 'fc_mask='),
        ('Invert', 'inv='),
        ('SampleAfterValue', 'period='),
        ('UMask', 'umask='),
        ('NodeType', 'type='),
        ('RdWrMask', 'rdwrmask='),
        ('EnAllCores', 'enallcores='),
        ('EnAllSlices', 'enallslices='),
        ('SliceId', 'sliceid='),
        ('ThreadMask', 'threadmask='),
    ]
    for key, value in event_fields:
      if key in jd and not is_zero(jd[key]):
        event += f',{value}{canonicalize_value(jd[key])}'
    if filter:
      event += f',{filter}'
    if msr:
      event += f',{msr}{msrval}'
    if self.desc and extra_desc:
      self.desc += extra_desc
    if self.long_desc and extra_desc:
      self.long_desc += extra_desc
    if self.desc and self.long_desc and self.desc == self.long_desc:
        # Avoid duplicated descriptions.
        self.long_desc = None
    if arch_std:
      if arch_std.lower() in _arch_std_events:
        event = _arch_std_events[arch_std.lower()].event
        # Copy from the architecture standard event to self for undefined fields.
        for attr, value in _arch_std_events[arch_std.lower()].__dict__.items():
          if hasattr(self, attr) and not getattr(self, attr):
            setattr(self, attr, value)
      else:
        raise argparse.ArgumentTypeError('Cannot find arch std event:', arch_std)

    self.event = real_event(self.name, event)
    # Keys of the JSON object that no code above looked at, set last so that
    # the copy of an architecture standard event above does not overwrite it.
    # A name that is a near miss for one the code reads, and whose name the
    # object does not carry with the same text, is almost certainly a
    # misspelling of it: the object lost the field the reader was looking for.
    # A name that is not a near miss is left alone, because a table is free to
    # carry metadata jevents.py has no use for.
    self.mistyped: Optional[Dict[str, Tuple[str, ...]]] = None
    if not _track:
      return
    assert isinstance(jd, _JsonObject)
    unread = jd.unread
    if unread:
      found = {}
      for key in unread:
        if key not in _hints:
          lowered = {name.lower(): name for name in _read_keys}
          # Two names can be equally close - RetirementLatencyMax and its Min -
          # and naming one of them would be a coin toss presented as an answer.
          match = difflib.get_close_matches(key.lower(), sorted(lowered), n=2, cutoff=0.8)
          _hints[key] = tuple(lowered[m] for m in match)
        hints = _hints[key]
        if not hints:
          continue
        # Reported even when the object also carries a name it could be a
        # misspelling of: two names can be equally close (RetirementLatencyMax
        # next to its Min, which can hold the same value), so a matching value
        # does not say which one this key was meant to be, and suppressing on
        # it hid a typo of the other.  Either way this is a key that nothing
        # reads, which is what the check reports.
        found[key] = hints
      if found:
        self.mistyped = found

  def __repr__(self) -> str:
    """String representation primarily for debugging."""
    s = '{\n'
    for attr, value in self.__dict__.items():
      if value:
        s += f'\t{attr} = {value},\n'
    return s + '}'

  def build_c_string(self, is_metric: bool) -> str:
    s = ''
    for attr in _json_metric_attributes if is_metric else _json_event_attributes:
      x = getattr(self, attr)
      if is_metric and x and attr == 'metric_expr':
        # Convert parsed metric expressions into a string. Slashes
        # must be doubled in the file.
        x = x.ToPerfJson().replace('\\', '\\\\')
      if is_metric and x and attr == 'metric_threshold':
        x = x.replace('\\', '\\\\')
      if attr in _json_enum_attributes:
        s += x if x else '0'
      else:
        s += f'{x}\\000' if x else '\\000'
    return s

  def to_c_string(self, is_metric: bool) -> str:
    """Representation of the event as a C struct initializer."""

    def make_comment(s: str) -> str:
        s = s.replace('*/', r'\*\/')
        return f'\t/* {s} */\n' if len(s) < 80 else f'\t/* {s[0:80]}... */\n'

    s = self.build_c_string(is_metric)
    assert _bcs is not None
    return f'{make_comment(s)}\t{{ { _bcs.offsets[s] } }},\n'


def _report_mistyped_keys() -> bool:
  """Report the JSON keys that jevents.py did not look for.

  jevents.py takes the fields it wants out of each object by name.  A key
  spelled differently from the name it looks for is never read, the object is
  built without whatever the field held, and the build says nothing; that is
  how "BriefDescript6ion" in the AMD tables and "PublicDescrition" in the
  AmpereOneX mmu table got in.  A name that is a near miss for one jevents.py
  reads is reported, with the spelling it was probably meant to be and the
  files carrying it.  A name that is not a near miss is not reported: a
  table may carry metadata for another reader, and reporting it would mean
  keeping a list of such names in this file that every vendor adding one
  would have to edit.

  A table that cannot be parsed is reported the same way and does not stop
  the rest of the tree from being read, so one broken file does not hide the
  misspellings in the other 1000.
  """
  assert _args is not None
  found: Dict[str, collections.Counter] = {}
  hints: Dict[str, Tuple[str, ...]] = {}
  objects = 0
  for (path, _), events in _json_cache.items():
    for event in events:
      if not event.mistyped:
        continue
      objects += 1
      for key, hint in event.mistyped.items():
        found.setdefault(key, collections.Counter())[path] += 1
        hints.setdefault(key, hint)
  if not found:
    return False

  paths = {path for files in found.values() for path in files}
  start = _args.starting_dir
  print(f'jevents: error: {objects} object(s) in '
        f'{len(paths)} file(s) carry a key that looks like a misspelling:', file=sys.stderr)
  for key in sorted(found):
    files = found[key]
    guess = ' or '.join(repr(name) for name in hints[key])
    print(f'  {key!r}, did you mean {guess}? ({sum(files.values())} object(s) in '
          f'{len(files)} file(s)):', file=sys.stderr)
    where = sorted(os.path.relpath(path, start) for path in files)
    for path in where[:5]:
      print(f'    {path}', file=sys.stderr)
    if len(where) > 5:
      print(f'    ... and {len(where) - 5} more file(s)', file=sys.stderr)

  return True


def _report_metrics_without_expr() -> bool:
  """Report the metrics that carry a name but no expression.

  A MetricExpr key spelled another way is not read, so the object keeps its
  name and loses its expression.  Unlike the key report above this does not
  depend on how close a spelling is: a metric the rewrite cannot handle would
  fail a build however the lost key was spelled.
  """
  assert _args is not None
  start = _args.starting_dir
  missing = sorted((os.path.relpath(path, start), event.metric_name)
                   for (path, _), events in _json_cache.items()
                   for event in events
                   if event.metric_name and event.metric_expr is None)
  if not missing:
    return False
  print(f'jevents: error: {len(missing)} metric(s) have a name but no '
        f'expression, so their MetricExpr key is missing or misspelled:',
        file=sys.stderr)
  for where, name in missing[:20]:
    print(f'  {name!r} in {where}', file=sys.stderr)
  if len(missing) > 20:
    print(f'    ... and {len(missing) - 20} more metric(s)', file=sys.stderr)
  return True


_json_cache: Dict[Tuple[str, str], Sequence[JsonEvent]] = {}
def _read_json_events_impl(path: str, topic: str) -> Sequence[JsonEvent]:
  """Read json events from the specified file."""
  try:
    with open(path, encoding='utf-8') as f:
      events = json.load(f, object_hook=JsonEvent)
  except BaseException:
    if not _track:
      print(f'jevents: error: Exception processing {path}', file=sys.stderr)
    raise
  metrics: list[Tuple[str, str, metric.Expression]] = []
  for event in events:
    event.topic = topic
    if event.metric_name and event.metric_expr is None:
      # A MetricName without a MetricExpr leaves nothing to put in the
      # generated tables, whether or not the name has a dash, so a build must
      # not go on.  Name the metric instead of letting the table printer
      # assert on the None; --check reports it and keeps reading the rest.
      if not _track:
        raise RuntimeError(f'Metric {event.metric_name!r} has no MetricExpr')
      continue
    if event.metric_name and '-' not in event.metric_name:
      metrics.append((event.pmu, event.metric_name, event.metric_expr))
  updates = metric.RewriteMetricsInTermsOfOthers(metrics)
  if updates:
    for event in events:
      if event.metric_name in updates:
        event.metric_expr = updates[event.metric_name]

  return events

def read_json_events(path: str, topic: str) -> Sequence[JsonEvent]:
  key = (path, topic)
  if key not in _json_cache:
    _json_cache[key] = _read_json_events_impl(path, topic)
  return _json_cache[key]

def preprocess_arch_std_files(archpath: str, failures: Optional[List[Tuple[str, Exception]]] = None) -> None:
  """Read in all architecture standard events.

  A failure is raised, or appended to failures when the caller can carry on
  without the table; either way the tables after it are still read.
  """
  for item in os.scandir(archpath):
    if not item.is_file() or not item.name.endswith('.json'):
      continue
    try:
      for event in read_json_events(item.path, topic=''):
        if event.name:
          _arch_std_events[event.name.lower()] = event
        if event.metric_name:
          _arch_std_events[event.metric_name.lower()] = event
    except Exception as e:
        failure = RuntimeError(f'Failure processing \'{item.name}\' in \'{archpath}\': {e}')
        if failures is None:
          raise failure from e
        failures.append((item.path, failure))


def add_events_table_entries(item: os.DirEntry, topic: str) -> None:
  """Add contents of file to _pending_events table."""
  for e in read_json_events(item.path, topic):
    if e.name:
      _pending_events.append(e)
    if e.metric_name and not any(e.metric_name == x.metric_name and
                                 e.pmu == x.pmu for x in _pending_metrics):
      _pending_metrics.append(e)


def print_pending_events() -> None:
  """Optionally close events table."""

  def event_cmp_key(j: JsonEvent) -> Tuple[str, str, bool, str, str]:
    def fix_none(s: Optional[str]) -> str:
      if s is None:
        return ''
      return s

    return (fix_none(j.pmu).replace(',','_'), fix_none(j.name), j.desc is not None, fix_none(j.topic),
            fix_none(j.metric_name))

  global _pending_events
  if not _pending_events:
    return

  assert _pending_events_tblname is not None
  if _pending_events_tblname.endswith('_sys'):
    _sys_event_tables.append(_pending_events_tblname)
  else:
    _event_tables.append(_pending_events_tblname)

  first = True
  last_pmu = None
  last_name = None
  pmus: Set[Tuple[str, str]] = set()
  assert _args is not None
  for event in sorted(_pending_events, key=event_cmp_key):
    if last_pmu and last_pmu == event.pmu:
      assert event.name != last_name, f"Duplicate event: {last_pmu}/{last_name}/ in {_pending_events_tblname}"
    if event.pmu != last_pmu:
      if not first:
        _args.output_file.write('};\n')
      pmu_name = event.pmu.replace(',', '_')
      _args.output_file.write(
          f'static const struct compact_pmu_event {_pending_events_tblname}_{pmu_name}[] = {{\n')
      first = False
      last_pmu = event.pmu
      pmus.add((event.pmu, pmu_name))

    _args.output_file.write(event.to_c_string(is_metric=False))
    last_name = event.name
  _pending_events = []

  _args.output_file.write(f"""
}};

static const struct pmu_table_entry {_pending_events_tblname}[] = {{
""")
  for (pmu, tbl_pmu) in sorted(pmus):
    pmu_name = f"{pmu}\\000"
    _args.output_file.write(f"""\t{{
\t\t.entries = {_pending_events_tblname}_{tbl_pmu},
\t\t.num_entries = ARRAY_SIZE({_pending_events_tblname}_{tbl_pmu}),
\t\t.pmu_name = {{ {_bcs.offsets[pmu_name]} /* {pmu_name} */ }},
\t}},
""")
  _args.output_file.write('};\n\n')

def print_pending_metrics() -> None:
  """Optionally close metrics table."""

  def metric_cmp_key(j: JsonEvent) -> Tuple[str, str, str, str]:
    def fix_none(s: Optional[str]) -> str:
      if s is None:
        return ''
      return s

    assert j.metric_expr is not None
    return (fix_none(j.pmu), fix_none(j.metric_name), j.metric_expr.ToPerfJson(),
            fix_none(j.desc))

  global _pending_metrics
  if not _pending_metrics:
    return

  assert _pending_metrics_tblname is not None
  if _pending_metrics_tblname.endswith('_sys'):
    _sys_metric_tables.append(_pending_metrics_tblname)
  else:
    _metric_tables.append(_pending_metrics_tblname)

  first = True
  last_pmu = None
  pmus: Set[Tuple[str, str]] = set()
  assert _args is not None
  for m in sorted(_pending_metrics, key=metric_cmp_key):
    if m.pmu != last_pmu:
      if not first:
        _args.output_file.write('};\n')
      pmu_name = m.pmu.replace(',', '_')
      _args.output_file.write(
          f'static const struct compact_pmu_event {_pending_metrics_tblname}_{pmu_name}[] = {{\n')
      first = False
      last_pmu = m.pmu
      pmus.add((m.pmu, pmu_name))

    _args.output_file.write(m.to_c_string(is_metric=True))
  _pending_metrics = []

  _args.output_file.write(f"""
}};

static const struct pmu_table_entry {_pending_metrics_tblname}[] = {{
""")
  for (pmu, tbl_pmu) in sorted(pmus):
    pmu_name = f"{pmu}\\000"
    _args.output_file.write(f"""\t{{
\t\t.entries = {_pending_metrics_tblname}_{tbl_pmu},
\t\t.num_entries = ARRAY_SIZE({_pending_metrics_tblname}_{tbl_pmu}),
\t\t.pmu_name = {{ {_bcs.offsets[pmu_name]} /* {pmu_name} */ }},
\t}},
""")
  _args.output_file.write('};\n\n')

def get_topic(topic: str) -> str:
  if topic.endswith('metrics.json'):
    return 'metrics'
  return topic.removesuffix('.json').replace('-', ' ')

def preprocess_one_file(parents: Sequence[str], item: os.DirEntry) -> None:
  if item.is_dir():
    return

  # base dir or too deep
  level = len(parents)
  if level == 0 or level > 4:
    return

  # Ignore other directories. If the file name does not have a .json
  # extension, ignore it. It could be a readme.txt for instance.
  if not item.is_file() or not item.name.endswith('.json'):
    return

  assert _bcs is not None
  if item.name.endswith('metricgroups.json'):
    with open(item.path, encoding='utf-8') as f:
      metricgroup_descriptions = json.load(f)
    for mgroup in metricgroup_descriptions:
      assert len(mgroup) > 1, parents
      description = f"{metricgroup_descriptions[mgroup]}\\000"
      mgroup = f"{mgroup}\\000"
      _bcs.add(mgroup, is_metric=True)
      _bcs.add(description, is_metric=True)
      _metricgroups[mgroup] = description
    return

  topic = get_topic(item.name)
  for event in read_json_events(item.path, topic):
    pmu_name = f"{event.pmu}\\000"
    if event.name:
      _bcs.add(pmu_name, is_metric=False)
      _bcs.add(event.build_c_string(is_metric=False), is_metric=False)
    if event.metric_name:
      pmu_name = f"{event.pmu}\\000"
      _bcs.add(pmu_name, is_metric=True)
      _bcs.add(event.build_c_string(is_metric=True), is_metric=True)

def process_one_file(parents: Sequence[str], item: os.DirEntry) -> None:
  """Process a JSON file during the main walk."""
  def is_leaf_dir_ignoring_sys(path: str) -> bool:
    for item in os.scandir(path):
      if item.is_dir() and item.name != 'sys':
        return False
    return True

  # Model directories are leaves (ignoring possible sys
  # directories). The FTW will walk into the directory next. Flush
  # pending events and metrics and update the table names for the new
  # model directory.
  if item.is_dir() and is_leaf_dir_ignoring_sys(item.path):
    print_pending_events()
    print_pending_metrics()

    global _pending_events_tblname
    _pending_events_tblname = file_name_to_table_name('pmu_events_', parents, item.name)
    global _pending_metrics_tblname
    _pending_metrics_tblname = file_name_to_table_name('pmu_metrics_', parents, item.name)

    if item.name == 'sys':
      _sys_event_table_to_metric_table_mapping[_pending_events_tblname] = _pending_metrics_tblname
    return

  # base dir or too deep
  level = len(parents)
  if level == 0 or level > 4:
    return

  # Ignore other directories. If the file name does not have a .json
  # extension, ignore it. It could be a readme.txt for instance.
  if not item.is_file() or not item.name.endswith('.json') or item.name.endswith('metricgroups.json'):
    return

  add_events_table_entries(item, get_topic(item.name))


def print_mapping_table(archs: Sequence[str]) -> None:
  """Read the mapfile and generate the struct from cpuid string to event table."""
  assert _args is not None
  _args.output_file.write("""
/* Struct used to make the PMU event table implementation opaque to callers. */
struct pmu_events_table {
\tconst struct pmu_table_entry *pmus;
\tuint32_t num_pmus;
};

/* Struct used to make the PMU metric table implementation opaque to callers. */
struct pmu_metrics_table {
\tconst char *name;
\tconst struct pmu_table_entry *pmus;
\tuint32_t num_pmus;
};

/*
 * Map a CPU to its table of PMU events. The CPU is identified by the
 * cpuid field, which is an arch-specific identifier for the CPU.
 * The identifier specified in tools/perf/pmu-events/arch/xxx/mapfile
 * must match the get_cpuid_str() in tools/perf/arch/xxx/util/header.c)
 *
 * The  cpuid can contain any character other than the comma.
 */
struct pmu_events_map {
\tconst char *arch;
\tconst char *cpuid;
\tstruct pmu_events_table event_table;
\tstruct pmu_metrics_table metric_table;
};

/*
 * Global table mapping each known CPU for the architecture to its
 * table of PMU events.
 */
static const struct pmu_events_map pmu_events_map[] = {
""")
  for arch in archs:
    if arch == 'test':
      _args.output_file.write("""{
\t.arch = "testarch",
\t.cpuid = "testcpu",
\t.event_table = {
\t\t.pmus = pmu_events__test_soc_cpu,
\t\t.num_pmus = ARRAY_SIZE(pmu_events__test_soc_cpu),
\t},
\t.metric_table = {
\t\t.name = "test_soc_cpu",
\t\t.pmus = pmu_metrics__test_soc_cpu,
\t\t.num_pmus = ARRAY_SIZE(pmu_metrics__test_soc_cpu),
\t}
},
""")
    elif arch == 'common':
      _args.output_file.write("""{
\t.arch = "common",
\t.cpuid = "common",
\t.event_table = {
\t\t.pmus = pmu_events__common,
\t\t.num_pmus = ARRAY_SIZE(pmu_events__common),
\t},
\t.metric_table = {
\t\t.name = "common",
\t\t.pmus = pmu_metrics__common,
\t\t.num_pmus = ARRAY_SIZE(pmu_metrics__common),
\t},
},
""")
    else:
      with open(f'{_args.starting_dir}/{arch}/mapfile.csv', encoding='utf-8') as csvfile:
        table = csv.reader(csvfile)
        first = True
        for row in table:
          # Skip the first row or any row beginning with #.
          if not first and len(row) > 0 and not row[0].startswith('#'):
            event_tblname = file_name_to_table_name('pmu_events_', [], row[2].replace('/', '_'))
            if event_tblname in _event_tables:
              event_size = f'ARRAY_SIZE({event_tblname})'
            else:
              event_tblname = 'NULL'
              event_size = '0'
            metric_tblname = file_name_to_table_name('pmu_metrics_', [], row[2].replace('/', '_'))
            if metric_tblname in _metric_tables:
              metric_name = f'"{metric_tblname.replace("pmu_metrics__", "")}"'
              metric_size = f'ARRAY_SIZE({metric_tblname})'
            else:
              metric_name = 'NULL'
              metric_tblname = 'NULL'
              metric_size = '0'
            if event_size == '0' and metric_size == '0':
              continue
            cpuid = row[0].replace('\\', '\\\\')
            _args.output_file.write(f"""{{
\t.arch = "{arch}",
\t.cpuid = "{cpuid}",
\t.event_table = {{
\t\t.pmus = {event_tblname},
\t\t.num_pmus = {event_size}
\t}},
\t.metric_table = {{
\t\t.name = {metric_name},
\t\t.pmus = {metric_tblname},
\t\t.num_pmus = {metric_size}
\t}}
}},
""")
          first = False

  _args.output_file.write("""{
\t.arch = 0,
\t.cpuid = 0,
\t.event_table = { 0, 0 },
\t.metric_table = { 0 },
}
};
""")


def print_metric_table_functions() -> None:
  assert _args is not None
  _args.output_file.write("""
const char *pmu_metrics_table__name(const struct pmu_metrics_table *table)
{
\treturn table ? table->name : NULL;
}

int pmu_metrics_table__iterate_tables(pmu_metrics_table_iter_t fn, void *data)
{
\tsize_t i;
\tint ret;

\tfor (i = 0; pmu_events_map[i].cpuid; i++) {
\t\tsize_t j;
\t\tbool found = false;

\t\tif (!pmu_events_map[i].metric_table.pmus)
\t\t\tcontinue;
\t\tfor (j = 0; j < i; j++) {
\t\t\tif (pmu_events_map[j].metric_table.pmus ==
\t\t\t    pmu_events_map[i].metric_table.pmus) {
\t\t\t\tfound = true;
\t\t\t\tbreak;
\t\t\t}
\t\t}
\t\tif (found)
\t\t\tcontinue;
\t\tret = fn(&pmu_events_map[i].metric_table, data);
\t\tif (ret)
\t\t\treturn ret;
\t}
\tfor (i = 0; pmu_sys_event_tables[i].name; i++) {
\t\tif (!pmu_sys_event_tables[i].metric_table.pmus)
\t\t\tcontinue;
\t\tret = fn(&pmu_sys_event_tables[i].metric_table, data);
\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}
""")


def print_system_mapping_table() -> None:
  """C struct mapping table array for tables from /sys directories."""
  assert _args is not None
  _args.output_file.write("""
struct pmu_sys_events {
\tconst char *name;
\tstruct pmu_events_table event_table;
\tstruct pmu_metrics_table metric_table;
};

static const struct pmu_sys_events pmu_sys_event_tables[] = {
""")
  printed_metric_tables = []
  for tblname in _sys_event_tables:
    _args.output_file.write(f"""\t{{
\t\t.event_table = {{
\t\t\t.pmus = {tblname},
\t\t\t.num_pmus = ARRAY_SIZE({tblname})
\t\t}},""")
    metric_tblname = _sys_event_table_to_metric_table_mapping[tblname]
    if metric_tblname in _sys_metric_tables:
      _args.output_file.write(f"""
\t\t.metric_table = {{
\t\t\t.name = "{metric_tblname.replace('pmu_metrics__', '')}",
\t\t\t.pmus = {metric_tblname},
\t\t\t.num_pmus = ARRAY_SIZE({metric_tblname})
\t\t}},""")
      printed_metric_tables.append(metric_tblname)
    _args.output_file.write(f"""
\t\t.name = \"{tblname}\",
\t}},
""")
  for tblname in _sys_metric_tables:
    if tblname in printed_metric_tables:
      continue
    _args.output_file.write(f"""\t{{
\t\t.metric_table = {{
\t\t\t.name = "{tblname.replace('pmu_metrics__', '')}",
\t\t\t.pmus = {tblname},
\t\t\t.num_pmus = ARRAY_SIZE({tblname})
\t\t}},
\t\t.name = \"{tblname}\",
\t}},
""")
  _args.output_file.write("""\t{
\t\t.event_table = { 0, 0 },
\t\t.metric_table = { 0 },
\t},
};

static void decompress_event(int offset, struct pmu_event *pe)
{
\tconst char *p = &big_c_string[offset];
""")
  for attr in _json_event_attributes:
    _args.output_file.write(f'\n\tpe->{attr} = ')
    if attr in _json_enum_attributes:
      _args.output_file.write("*p - '0';\n")
    else:
      _args.output_file.write("(*p == '\\0' ? NULL : p);\n")
    if attr == _json_event_attributes[-1]:
      continue
    if attr in _json_enum_attributes:
      _args.output_file.write('\tp++;')
    else:
      _args.output_file.write('\twhile (*p++);')
  _args.output_file.write("""}

static void decompress_metric(int offset, struct pmu_metric *pm)
{
\tconst char *p = &big_c_string[offset];
""")
  for attr in _json_metric_attributes:
    _args.output_file.write(f'\n\tpm->{attr} = ')
    if attr in _json_enum_attributes:
      _args.output_file.write("*p - '0';\n")
    else:
      _args.output_file.write("(*p == '\\0' ? NULL : p);\n")
    if attr == _json_metric_attributes[-1]:
      continue
    if attr in _json_enum_attributes:
      _args.output_file.write('\tp++;')
    else:
      _args.output_file.write('\twhile (*p++);')
  _args.output_file.write("""}

static int pmu_events_table__for_each_event_pmu(const struct pmu_events_table *table,
\t\t\t\t\t\tconst struct pmu_table_entry *pmu,
\t\t\t\t\t\tpmu_event_iter_fn fn,
\t\t\t\t\t\tvoid *data)
{
\tint ret;
\tstruct pmu_event pe = {
\t\t.pmu = &big_c_string[pmu->pmu_name.offset],
\t};

\tfor (uint32_t i = 0; i < pmu->num_entries; i++) {
\t\tdecompress_event(pmu->entries[i].offset, &pe);
\t\tif (!pe.name)
\t\t\tcontinue;
\t\tret = fn(&pe, table, data);
\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
 }

static int pmu_events_table__find_event_pmu(const struct pmu_events_table *table,
\t\t\t\t\t    const struct pmu_table_entry *pmu,
\t\t\t\t\t    const char *name,
\t\t\t\t\t    pmu_event_iter_fn fn,
\t\t\t\t\t    void *data)
{
\tstruct pmu_event pe = {
\t\t.pmu = &big_c_string[pmu->pmu_name.offset],
\t};
\tint low = 0, high = pmu->num_entries - 1;

\twhile (low <= high) {
\t\tint cmp, mid = (low + high) / 2;

\t\tdecompress_event(pmu->entries[mid].offset, &pe);

\t\tif (!pe.name && !name)
\t\t\tgoto do_call;

\t\tif (!pe.name && name) {
\t\t\tlow = mid + 1;
\t\t\tcontinue;
\t\t}
\t\tif (pe.name && !name) {
\t\t\thigh = mid - 1;
\t\t\tcontinue;
\t\t}

\t\tcmp = strcasecmp(pe.name, name);
\t\tif (cmp < 0) {
\t\t\tlow = mid + 1;
\t\t\tcontinue;
\t\t}
\t\tif (cmp > 0) {
\t\t\thigh = mid - 1;
\t\t\tcontinue;
\t\t}
  do_call:
\t\treturn fn ? fn(&pe, table, data) : 0;
\t}
\treturn PMU_EVENTS__NOT_FOUND;
}

int pmu_events_table__for_each_event(const struct pmu_events_table *table,
\t\t\t\t    struct perf_pmu *pmu,
\t\t\t\t    pmu_event_iter_fn fn,
\t\t\t\t    void *data)
{
\tif (!table)
\t\treturn 0;
\tfor (size_t i = 0; i < table->num_pmus; i++) {
\t\tconst struct pmu_table_entry *table_pmu = &table->pmus[i];
\t\tconst char *pmu_name = &big_c_string[table_pmu->pmu_name.offset];
\t\tint ret;

\t\tif (pmu && !perf_pmu__name_wildcard_match(pmu, pmu_name))
\t\t\tcontinue;

\t\tret = pmu_events_table__for_each_event_pmu(table, table_pmu, fn, data);
\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}

int pmu_events_table__find_event(const struct pmu_events_table *table,
\t\t\t\t struct perf_pmu *pmu,
\t\t\t\t const char *name,
\t\t\t\t pmu_event_iter_fn fn,
\t\t\t\t void *data)
{
\tif (!table)
\t\treturn PMU_EVENTS__NOT_FOUND;
\tfor (size_t i = 0; i < table->num_pmus; i++) {
\t\tconst struct pmu_table_entry *table_pmu = &table->pmus[i];
\t\tconst char *pmu_name = &big_c_string[table_pmu->pmu_name.offset];
\t\tint ret;

\t\tif (pmu && !perf_pmu__name_wildcard_match(pmu, pmu_name))
\t\t\tcontinue;

\t\tret = pmu_events_table__find_event_pmu(table, table_pmu, name, fn, data);
\t\tif (ret != PMU_EVENTS__NOT_FOUND)
\t\t\treturn ret;
\t}
\treturn PMU_EVENTS__NOT_FOUND;
}

size_t pmu_events_table__num_events(const struct pmu_events_table *table, struct perf_pmu *pmu)
{
\tsize_t count = 0;

\tif (!table)
\t\treturn 0;
\tfor (size_t i = 0; i < table->num_pmus; i++) {
\t\tconst struct pmu_table_entry *table_pmu = &table->pmus[i];
\t\tconst char *pmu_name = &big_c_string[table_pmu->pmu_name.offset];

\t\tif (perf_pmu__name_wildcard_match(pmu, pmu_name))
\t\t\tcount += table_pmu->num_entries;
\t}
\treturn count;
}

static int pmu_metrics_table__for_each_metric_pmu(const struct pmu_metrics_table *table,
\t\t\t\t\t\tconst struct pmu_table_entry *pmu,
\t\t\t\t\t\tpmu_metric_iter_fn fn,
\t\t\t\t\t\tvoid *data)
{
\tint ret;
\tstruct pmu_metric pm = {
\t\t.pmu = &big_c_string[pmu->pmu_name.offset],
\t};

\tfor (uint32_t i = 0; i < pmu->num_entries; i++) {
\t\tdecompress_metric(pmu->entries[i].offset, &pm);
\t\tif (!pm.metric_expr)
\t\t\tcontinue;
\t\tret = fn(&pm, table, data);
\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}

static int pmu_metrics_table__find_metric_pmu(const struct pmu_metrics_table *table,
\t\t\t\t\t    const struct pmu_table_entry *pmu,
\t\t\t\t\t    const char *metric,
\t\t\t\t\t    pmu_metric_iter_fn fn,
\t\t\t\t\t    void *data)
{
\tstruct pmu_metric pm = {
\t\t.pmu = &big_c_string[pmu->pmu_name.offset],
\t};
\tint low = 0, high = pmu->num_entries - 1;

\twhile (low <= high) {
\t\tint cmp, mid = (low + high) / 2;

\t\tdecompress_metric(pmu->entries[mid].offset, &pm);

\t\tif (!pm.metric_name && !metric)
\t\t\tgoto do_call;

\t\tif (!pm.metric_name && metric) {
\t\t\tlow = mid + 1;
\t\t\tcontinue;
\t\t}
\t\tif (pm.metric_name && !metric) {
\t\t\thigh = mid - 1;
\t\t\tcontinue;
\t\t}

\t\tcmp = strcmp(pm.metric_name, metric);
\t\tif (cmp < 0) {
\t\t\tlow = mid + 1;
\t\t\tcontinue;
\t\t}
\t\tif (cmp > 0) {
\t\t\thigh = mid - 1;
\t\t\tcontinue;
\t\t}
  do_call:
\t\treturn fn ? fn(&pm, table, data) : 0;
\t}
\treturn PMU_METRICS__NOT_FOUND;
}

int pmu_metrics_table__for_each_metric(const struct pmu_metrics_table *table,
\t\t\t\t     pmu_metric_iter_fn fn,
\t\t\t\t     void *data)
{
\tif (!table)
\t\treturn 0;
\tfor (size_t i = 0; i < table->num_pmus; i++) {
\t\tint ret = pmu_metrics_table__for_each_metric_pmu(table, &table->pmus[i], fn, data);

\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}

int pmu_metrics_table__find_metric(const struct pmu_metrics_table *table,
\t\t\t\t struct perf_pmu *pmu,
\t\t\t\t const char *metric,
\t\t\t\t pmu_metric_iter_fn fn,
\t\t\t\t void *data)
{
\tif (!table)
\t\treturn 0;
\tfor (size_t i = 0; i < table->num_pmus; i++) {
\t\tconst struct pmu_table_entry *table_pmu = &table->pmus[i];
\t\tconst char *pmu_name = &big_c_string[table_pmu->pmu_name.offset];
\t\tint ret;

\t\tif (pmu && !perf_pmu__name_wildcard_match(pmu, pmu_name))
\t\t\tcontinue;

\t\tret = pmu_metrics_table__find_metric_pmu(table, table_pmu, metric, fn, data);
\t\tif (ret != PMU_METRICS__NOT_FOUND)
\t\t\treturn ret;
\t}
\treturn PMU_METRICS__NOT_FOUND;
}

static const struct pmu_events_map *map_for_cpu(struct perf_cpu cpu)
{
\tstatic struct {
\t\tconst struct pmu_events_map *map;
\t\tstruct perf_cpu cpu;
\t} last_result;
\tstatic struct {
\t\tconst struct pmu_events_map *map;
\t\tchar *cpuid;
\t} last_map_search;
\tstatic bool has_last_result, has_last_map_search;
\tconst struct pmu_events_map *map = NULL;
\tchar *cpuid = NULL;
\tsize_t i;

\tif (has_last_result && last_result.cpu.cpu == cpu.cpu)
\t\treturn last_result.map;

\tcpuid = get_cpuid_allow_env_override(cpu);

\t/*
\t * On some platforms which uses cpus map, cpuid can be NULL for
\t * PMUs other than CORE PMUs.
\t */
\tif (!cpuid)
\t\tgoto out_update_last_result;

\tif (has_last_map_search && !strcmp(last_map_search.cpuid, cpuid)) {
\t\tmap = last_map_search.map;
\t\tfree(cpuid);
\t} else {
\t\ti = 0;
\t\tfor (;;) {
\t\t\tmap = &pmu_events_map[i++];

\t\t\tif (!map->arch) {
\t\t\t\tmap = NULL;
\t\t\t\tbreak;
\t\t\t}

\t\t\tif (!strcmp_cpuid_str(map->cpuid, cpuid))
\t\t\t\tbreak;
\t\t}
\t\tfree(last_map_search.cpuid);
\t\tlast_map_search.cpuid = cpuid;
\t\tlast_map_search.map = map;
\t\thas_last_map_search = true;
\t}
out_update_last_result:
\tlast_result.cpu = cpu;
\tlast_result.map = map;
\thas_last_result = true;
\treturn map;
}

static const struct pmu_events_map *map_for_pmu(struct perf_pmu *pmu)
{
\tstruct perf_cpu cpu = { -1 };

\tif (pmu) {
\t\tfor (size_t i = 0; i < ARRAY_SIZE(pmu_events__common); i++) {
\t\t\tconst char *pmu_name = &big_c_string[pmu_events__common[i].pmu_name.offset];

\t\t\tif (!strcmp(pmu_name, pmu->name)) {
\t\t\t\tconst struct pmu_events_map *map = &pmu_events_map[0];

\t\t\t\twhile (strcmp("common", map->arch))
\t\t\t\t\tmap++;
\t\t\t\treturn map;
\t\t\t}
\t\t}
\t\tcpu = perf_cpu_map__min(pmu->cpus);
\t}
\treturn map_for_cpu(cpu);
}

const struct pmu_events_table *perf_pmu__find_events_table(struct perf_pmu *pmu)
{
\tconst struct pmu_events_map *map = map_for_pmu(pmu);

\tif (!map)
\t\treturn NULL;

\tif (!pmu)
\t\treturn &map->event_table;

\tfor (size_t i = 0; i < map->event_table.num_pmus; i++) {
\t\tconst struct pmu_table_entry *table_pmu = &map->event_table.pmus[i];
\t\tconst char *pmu_name = &big_c_string[table_pmu->pmu_name.offset];

\t\tif (perf_pmu__name_wildcard_match(pmu, pmu_name))
\t\t\treturn &map->event_table;
\t}
\treturn NULL;
}

const struct pmu_events_table *perf_pmu__default_core_events_table(void)
{
\tint i = 0;

\tfor (;;) {
\t\tconst struct pmu_events_map *map = &pmu_events_map[i++];

\t\tif (!map->arch)
\t\t\tbreak;

\t\tif (!strcmp(map->cpuid, "common"))
\t\t\treturn &map->event_table;
\t}
\treturn NULL;
}

const struct pmu_metrics_table *pmu_metrics_table__find(void)
{
\tstruct perf_cpu cpu = { -1 };
\tconst struct pmu_events_map *map = map_for_cpu(cpu);

\treturn map ? &map->metric_table : NULL;
}

const struct pmu_metrics_table *pmu_metrics_table__default(void)
{
\tint i = 0;

\tfor (;;) {
\t\tconst struct pmu_events_map *map = &pmu_events_map[i++];

\t\tif (!map->arch)
\t\t\tbreak;

\t\tif (!strcmp(map->cpuid, "common"))
\t\t\treturn &map->metric_table;
\t}
\treturn NULL;
}

const struct pmu_events_table *find_core_events_table(const char *arch, const char *cpuid)
{
\tfor (const struct pmu_events_map *tables = &pmu_events_map[0];
\t     tables->arch;
\t     tables++) {
\t\tif (!strcmp(tables->arch, arch) && !strcmp_cpuid_str(tables->cpuid, cpuid))
\t\t\treturn &tables->event_table;
\t}
\treturn NULL;
}

const struct pmu_metrics_table *find_core_metrics_table(const char *arch, const char *cpuid)
{
\tfor (const struct pmu_events_map *tables = &pmu_events_map[0];
\t     tables->arch;
\t     tables++) {
\t\tif (!strcmp(tables->arch, arch) && !strcmp_cpuid_str(tables->cpuid, cpuid))
\t\t\treturn &tables->metric_table;
\t}
\treturn NULL;
}

int pmu_for_each_core_event(pmu_event_iter_fn fn, void *data)
{
\tfor (const struct pmu_events_map *tables = &pmu_events_map[0];
\t     tables->arch;
\t     tables++) {
\t\tint ret = pmu_events_table__for_each_event(&tables->event_table,
\t\t\t\t\t\t\t   /*pmu=*/NULL, fn, data);

\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}

int pmu_for_each_core_metric(pmu_metric_iter_fn fn, void *data)
{
\tfor (const struct pmu_events_map *tables = &pmu_events_map[0];
\t     tables->arch;
\t     tables++) {
\t\tint ret = pmu_metrics_table__for_each_metric(&tables->metric_table, fn, data);

\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}

const struct pmu_events_table *find_sys_events_table(const char *name)
{
\tfor (const struct pmu_sys_events *tables = &pmu_sys_event_tables[0];
\t     tables->name;
\t     tables++) {
\t\tif (!strcmp(tables->name, name))
\t\t\treturn &tables->event_table;
\t}
\treturn NULL;
}

int pmu_for_each_sys_event(pmu_event_iter_fn fn, void *data)
{
\tfor (const struct pmu_sys_events *tables = &pmu_sys_event_tables[0];
\t     tables->name;
\t     tables++) {
\t\tint ret = pmu_events_table__for_each_event(&tables->event_table,
\t\t\t\t\t\t\t   /*pmu=*/NULL, fn, data);

\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}

int pmu_for_each_sys_metric(pmu_metric_iter_fn fn, void *data)
{
\tfor (const struct pmu_sys_events *tables = &pmu_sys_event_tables[0];
\t     tables->name;
\t     tables++) {
\t\tint ret = pmu_metrics_table__for_each_metric(&tables->metric_table, fn, data);

\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}
""")

def print_metricgroups() -> None:
  assert _args is not None
  _args.output_file.write("""
static const int metricgroups[][2] = {
""")
  for mgroup in sorted(_metricgroups):
    description = _metricgroups[mgroup]
    _args.output_file.write(
        f'\t{{ {_bcs.offsets[mgroup]}, {_bcs.offsets[description]} }}, /* {mgroup} => {description} */\n'
    )
  _args.output_file.write("""
};

const char *describe_metricgroup(const char *group)
{
\tint low = 0, high = (int)ARRAY_SIZE(metricgroups) - 1;

\twhile (low <= high) {
\t\tint mid = (low + high) / 2;
\t\tconst char *mgroup = &big_c_string[metricgroups[mid][0]];
\t\tint cmp = strcmp(mgroup, group);

\t\tif (cmp == 0)
\t\t\treturn &big_c_string[metricgroups[mid][1]];
\t\telse if (cmp < 0)
\t\t\tlow = mid + 1;
\t\telse
\t\t\thigh = mid - 1;
\t}
\treturn NULL;
}
""")

# Upper bound on the number of workers reading JSON files in parallel.
_max_parallel_workers = 32

def _parallel_worker_count(num_tasks: int) -> int:
  return max(1, min(getattr(os, 'process_cpu_count', os.cpu_count)() or 1,
                    _max_parallel_workers, num_tasks))

def _parallel_read_json_events(task: Tuple[str, str]) -> Tuple[str, str, Any]:
  path, topic = task
  try:
    return path, topic, _read_json_events_impl(path, topic)
  except Exception as e:
    if not _track:
      # The build stops here: keep the file and the reason in one message,
      # the pool adds the traceback.
      raise RuntimeError(f'Failure processing \'{path}\': {e}') from None
    # Carried back rather than raised: the parent knows the tree and can
    # report the file and keep going, which is the point of reading the
    # tables this build does not use.
    return path, topic, e

def _init_worker(std_events: dict, track: bool) -> None:
  global _arch_std_events, _track
  _arch_std_events = std_events
  _track = track

def main() -> None:
  global _args, _track

  def dir_path(path: str) -> str:
    """Validate path is a directory for argparse."""
    if os.path.isdir(path):
      return path
    raise argparse.ArgumentTypeError(f'\'{path}\' is not a valid directory')

  def ftw(path: str, parents: Sequence[str],
          action: Callable[[Sequence[str], os.DirEntry], None]) -> None:
    """Replicate the directory/file walking behavior of C's file tree walk."""
    assert _args is not None
    for item in sorted(os.scandir(path), key=lambda e: e.name):
      if _args.model != 'all' and item.is_dir():
        # Check if the model matches one in _args.model.
        if len(parents) == _args.model.split(',')[0].count('/'):
          # We're testing the correct directory.
          item_path = '/'.join(parents) + ('/' if len(parents) > 0 else '') + item.name
          if 'test' not in item_path and 'common' not in item_path and item_path not in _args.model.split(','):
            continue
      try:
        action(parents, item)
      except Exception as e:
        raise RuntimeError(f'Action failure for \'{item.name}\' in {parents}') from e
      if item.is_dir():
        ftw(item.path, list(parents) + [item.name], action)

  ap = argparse.ArgumentParser(description='Generate pmu-events.c from the json tables')
  ap.add_argument('arch', help='Architecture name like x86')
  ap.add_argument('model', nargs='?', help='''Select a model such as skylake to
reduce the code size.  Normally set to "all". For architectures like
ARM64 with an implementor/model, the model must include the implementor
such as "arm/cortex-a34".''',
                  default='all')
  ap.add_argument(
      'starting_dir',
      type=dir_path,
      help='Root of tree containing architecture directories containing json files'
  )
  ap.add_argument('output_file', nargs='?', default=None,
                  help='file to write the tables to, default standard output; '
                       'not written, and not opened, with --check')
  ap.add_argument('output_string_file', nargs='?', default=None,
                  help='file to write big_c_string to when it is to be kept '
                       'apart from the tables; ignored with --check')
  ap.add_argument('--check', action='store_true',
                  help='read the tables, report the keys that look like a '
                       'misspelling of a name this file reads on standard '
                       'error, and exit without writing any table; pass "all" '
                       'as both arch and model to cover the whole tree.  '
                       'Nothing is reported when every key is read and every '
                       'table parses.  The exit status is 0 when the tree is '
                       'clean, 1 when something was reported and 2 when a '
                       'table could not be read, so it can gate a script')
  _args = ap.parse_args()

  if _args.check and (_args.output_file is not None or _args.output_string_file is not None):
    ap.error('--check writes no table; drop the output arguments')
  if _args.check:
    if _args.arch == 'none':
      ap.error('--check needs an architecture to read')
    # The model only picks the tables a build needs; a check is about the
    # tree, so it reads all of it and the model means nothing here.
    _args.model = 'all'
    _track = True

  archs = []
  for item in os.scandir(_args.starting_dir):
    if not item.is_dir():
      continue
    if item.name == _args.arch or _args.arch == 'all' or item.name == 'test' or item.name == 'common':
      archs.append(item.name)

  if _args.check and _args.arch not in ('all', 'none') and _args.arch not in [
      item.name for item in os.scandir(_args.starting_dir) if item.is_dir()]:
    print(f'jevents: error: no architecture directory named \'{_args.arch}\' '
          f'under \'{_args.starting_dir}\'', file=sys.stderr)
    sys.exit(2)
  if not archs and _args.arch != 'none':
    raise IOError(f'Missing architecture directory \'{_args.arch}\'')

  archs.sort()
  import concurrent.futures
  tasks = []
  def collect_json(parents: Sequence[str], item: os.DirEntry) -> None:
    if len(parents) == 0:
      return
    if item.is_file() and item.name.endswith('.json') and not item.name.endswith('metricgroups.json'):
      tasks.append((item.path, get_topic(item.name)))

  failed: List[Tuple[str, Exception]] = []
  try:
    for arch in archs:
      arch_path = f'{_args.starting_dir}/{arch}'
      preprocess_arch_std_files(arch_path, failed if _args.check else None)
      ftw(arch_path, [], collect_json)

    if not tasks and not _args.check and _args.arch != 'none':
      print(f'jevents: error: no event table under \'{_args.starting_dir}\' '
            f'matched arch \'{_args.arch}\'', file=sys.stderr)
      sys.exit(1)

    with concurrent.futures.ProcessPoolExecutor(max_workers=_parallel_worker_count(len(tasks)),
                                                initializer=_init_worker,
                                                initargs=(_arch_std_events, _args.check)) as executor:
      for path, topic, events in executor.map(_parallel_read_json_events, tasks):
        if isinstance(events, Exception):
          if not _args.check:
            raise RuntimeError(f'Failure processing \'{path}\'') from events
          failed.append((path, events))
        else:
          _json_cache[(path, topic)] = events
  except (RuntimeError, ValueError, OSError, argparse.ArgumentTypeError) as e:
    if not _args.check:
      raise
    failed.append((_args.starting_dir, e))

  if _args.check:
    # A table this check does not need is reported, not fatal: the check reads
    # the whole tree and a caller only asked about one part of it.
    for path, error in failed:
      text = str(error)
      # The architecture standard preprocess names the file and its directory
      # already, so prefixing the path here only repeats it.
      if text.startswith('Failure processing'):
        print(f'jevents: error: {text}', file=sys.stderr)
      else:
        print(f'jevents: error: '
              f'{os.path.relpath(path, _args.starting_dir)}: {text}',
              file=sys.stderr)
    reported = _report_mistyped_keys()
    reported = _report_metrics_without_expr() or reported
    if failed:
      sys.exit(2)
    sys.exit(1 if reported else 0)

  for arch in archs:
    arch_path = f'{_args.starting_dir}/{arch}'
    ftw(arch_path, [], preprocess_one_file)

  assert _bcs is not None
  _bcs.compute()

  # Everything that reads a table has run by now, so opening the output here
  # cannot truncate one on a failure: --check leaves the files it was given
  # alone, and a table that does not parse stops before this point.
  if _args.output_file in (None, '-'):
    _args.output_file = sys.stdout
  else:
    try:
      _args.output_file = open(_args.output_file, 'w', encoding='utf-8')
    except OSError as e:
      ap.error(f'argument output_file: {e}')
  if _args.output_string_file == '-':
    _args.output_string_file = sys.stdout
  elif _args.output_string_file is not None:
    try:
      _args.output_string_file = open(_args.output_string_file, 'w', encoding='utf-8')
    except OSError as e:
      ap.error(f'argument output_string_file: {e}')
  _args.output_file.write(f"""/* SPDX-License-Identifier: GPL-2.0 */
/* THIS FILE WAS AUTOGENERATED BY `jevents.py arch={_args.arch} model={_args.model}` ! */
""")
  _args.output_file.write("""
#include <pmu-events/pmu-events.h>
#include "util/header.h"
#include "util/pmu.h"
#include <string.h>
#include <stddef.h>

struct compact_pmu_event {
\tint offset;
};

struct pmu_table_entry {
\tconst struct compact_pmu_event *entries;
\tuint32_t num_entries;
\tstruct compact_pmu_event pmu_name;
};

""")

  _args.output_file.write('/* clang-format off */\n')
  if not _args.output_string_file:
    _args.output_file.write('static const char *const big_c_string =\n')
    for s in _bcs.big_string:
      _args.output_file.write(s)
    _args.output_file.write(';\n\n')
  else:
    _args.output_string_file.write('/* SPDX-License-Identifier: GPL-2.0 */\n')
    _args.output_string_file.write('/* Autogenerated by jevents.py */\n')
    _args.output_string_file.write('extern const char big_c_string[];\n')
    _args.output_string_file.write('const char big_c_string[] =\n')
    for s in _bcs.big_string:
      _args.output_string_file.write(s)
    _args.output_string_file.write(';\n')
    _args.output_file.write('extern const char big_c_string[];\n\n')
  for arch in archs:
    arch_path = f'{_args.starting_dir}/{arch}'
    ftw(arch_path, [], process_one_file)
    print_pending_events()
    print_pending_metrics()

  print_mapping_table(archs)
  print_system_mapping_table()
  _args.output_file.write('/* clang-format on */\n')
  print_metric_table_functions()
  print_metricgroups()
  _args.output_file.close()
  if _args.output_string_file:
    _args.output_string_file.close()

def _main() -> None:
  """Run main(), turning a failed check into exit status 2.

  The try lives in a function, not at module scope: a module-level
  `except ... as exc` binds a global, and every function here that uses `e`
  as a local then trips pylint's redefined-outer-name (W0621) in the
  pylint-pmu-events build target.
  """
  try:
    main()
  except SystemExit:
    raise
  except KeyboardInterrupt:
    raise
  except BaseException as exc:
    # A build should see the traceback; a check gives its caller a status,
    # and 2 is the one that says the tool could not do its job.
    if _args is not None and getattr(_args, 'check', False):
      print(f'jevents: error: {exc}', file=sys.stderr)
      sys.exit(2)
    raise

if __name__ == '__main__':
  _main()
