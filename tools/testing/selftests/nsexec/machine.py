# SPDX-License-Identifier: GPL-2.0
#
# Copyright (C) 2026 Opinsys Oy

"""Choice-tape state-machine engine with deterministic shrinking.

Every case is a pure function of (seed, scenario, case index): the case
seed drives the choice tape, and shrinking is bounded by attempt count
only, so re-running the same coordinates replays both the original
failure and its minimal counterexample.
"""

from __future__ import annotations

from collections.abc import Callable, Iterator, Sequence
from dataclasses import dataclass
import hashlib
import os
import random
import struct
from typing import ClassVar, TypeVar

T = TypeVar("T")


class SkipScenario(Exception):
    """Raised when a scenario's kernel capability or Kconfig is disabled."""


class _StopTrace(Exception):
    pass


class ChoiceStream:
    def __init__(
        self, *, seed: int | None = None, replay: Sequence[int] | None = None
    ) -> None:
        self._rng = random.Random(seed) if replay is None else None
        self._replay = list(replay) if replay is not None else None
        self._cursor = 0
        self.recorded: list[int] = []
        self.step_spans: list[tuple[int, int]] = []
        self._step_start: int | None = None

    def begin_step(self) -> None:
        self._step_start = len(self.recorded)

    def end_step(self) -> None:
        if self._step_start is not None:
            self.step_spans.append((self._step_start, len(self.recorded)))
            self._step_start = None

    def draw_int(self, lo: int, hi: int) -> int:
        span = hi - lo
        if self._replay is not None:
            if self._cursor >= len(self._replay):
                raise _StopTrace()
            val = min(self._replay[self._cursor], span)
            self._cursor += 1
        else:
            assert self._rng is not None
            val = self._rng.randint(0, span) if span > 0 else 0
        self.recorded.append(val)
        return lo + val

    def draw_bool(self) -> bool:
        return self.draw_int(0, 1) == 1

    def pick(self, items: Sequence[T]) -> T:
        return items[self.draw_int(0, len(items) - 1)]

    def weighted(self, rules: Sequence[tuple[int, T]]) -> T:
        point = self.draw_int(0, sum(w for w, _ in rules) - 1)
        acc = 0
        for weight, item in rules:
            acc += weight
            if point < acc:
                return item
        return rules[-1][1]


@dataclass(frozen=True)
class RunConfig:
    seed: int
    cases: int
    steps: int | None = None
    case: int | None = None


@dataclass(frozen=True)
class Failure:
    scenario: str
    case_name: str
    reason: str
    trace: tuple[str, ...]
    case_index: int

    def format_report(self, *, seed: int, cmd: str) -> str:
        target = (
            f"{self.scenario}.{self.case_name}"
            if self.case_name
            else self.scenario
        )
        lines = [
            f"scenario {target} failed (case {self.case_index}):",
            f"  reason: {self.reason}",
        ]
        if self.trace:
            lines.append("  steps:")
            lines.extend(f"    {line}" for line in self.trace)
        lines.append(
            f"  replay: NSEXEC_SEED=0x{seed:016x} "
            f"NSEXEC_CASE={self.case_index} {cmd} {self.scenario}"
        )
        return "\n".join(lines)


@dataclass(frozen=True)
class CaseResult:
    name: str
    failure: Failure | None = None


class ScenarioMachine:
    STEPS: ClassVar[int] = 20

    def __init__(self) -> None:
        self.trace: list[str] = []
        self.words: list[str] = []
        self._step_no = 0
        self._step_word = ""

    def word(self, token: str) -> None:
        self._step_word = token

    def note(self, msg: str) -> None:
        self.trace.append(f"[{self._step_no:02d}] {msg}")

    def run_step(self, tc: ChoiceStream) -> None:
        self._step_no += 1
        self._step_word = ""
        try:
            self.step(tc)
        finally:
            if self._step_word:
                self.words.append(self._step_word)
    def step(self, tc: ChoiceStream) -> None:
        raise NotImplementedError

    def check_invariants(self) -> None:
        pass

    def close(self) -> None:
        pass


class Machine:
    SHRINK_ATTEMPTS: ClassVar[int] = 48

    @staticmethod
    def parse_seed(raw: str) -> int:
        val = int(raw.strip(), 0)
        if val < 0 or val > 0xFFFFFFFFFFFFFFFF:
            raise ValueError("seed must be an unsigned 64-bit integer")
        return val

    @staticmethod
    def generate_seed() -> int:
        return int.from_bytes(os.urandom(8), "big")

    @staticmethod
    def _case_seed(seed: int, name: str, idx: int) -> int:
        h = hashlib.blake2b(digest_size=8)
        h.update(struct.pack(">QQ", seed & 0xFFFFFFFFFFFFFFFF, idx))
        h.update(name.encode("utf-8"))
        return int.from_bytes(h.digest(), "big")

    @staticmethod
    def _open_fd_count() -> int | None:
        try:
            return len(os.listdir("/proc/self/fd"))
        except OSError:
            return None

    @classmethod
    def _exec_trace(
        cls,
        factory: Callable[[], ScenarioMachine],
        tc: ChoiceStream,
        steps: int,
    ) -> tuple[str | None, list[str], str]:
        fds_before = cls._open_fd_count()
        machine = factory()
        reason: str | None = None
        try:
            machine.check_invariants()
            for _ in range(steps):
                tc.begin_step()
                try:
                    machine.run_step(tc)
                    machine.check_invariants()
                except _StopTrace:
                    break
                finally:
                    tc.end_step()
        except SkipScenario:
            raise
        except AssertionError as exc:
            reason = str(exc) or "assertion failed"
        except Exception as exc:
            reason = f"{type(exc).__name__}: {exc}"
        finally:
            trace = list(machine.trace)
            case_name = "_".join(machine.words)
            machine.close()
        if reason is None and fds_before is not None:
            fds_after = cls._open_fd_count()
            if fds_after is not None and fds_after > fds_before:
                reason = f"leaked {fds_after - fds_before} fd(s)"
        return reason, trace, case_name

    @classmethod
    def _shrink(
        cls,
        factory: Callable[[], ScenarioMachine],
        tc: ChoiceStream,
        reason: str,
        trace: list[str],
        case_name: str,
        steps: int,
    ) -> tuple[str, list[str], str]:
        """Minimise a failing tape by deleting steps, then lowering choices.

        Bounded by attempt count rather than wall-clock time so that the
        result is a function of the failing case alone.
        """
        recorded = list(tc.recorded)
        spans = list(tc.step_spans)
        attempts = 0

        def accept(cand: list[int]) -> bool:
            nonlocal attempts, recorded, spans, reason, trace, case_name
            if attempts >= cls.SHRINK_ATTEMPTS or not cand:
                return False
            attempts += 1
            ctc = ChoiceStream(replay=cand)
            c_reason, c_trace, c_name = cls._exec_trace(factory, ctc, steps)
            if c_reason is None:
                return False
            recorded = list(ctc.recorded)
            spans = list(ctc.step_spans)
            reason, trace, case_name = c_reason, c_trace, c_name
            return True

        chunk = max(1, len(spans) // 2)
        while chunk >= 1 and attempts < cls.SHRINK_ATTEMPTS:
            idx = len(spans) - chunk
            moved = False
            while idx >= 0 and len(spans) > 1:
                if attempts >= cls.SHRINK_ATTEMPTS:
                    break
                lo, hi = spans[idx][0], spans[idx + chunk - 1][1]
                if accept(recorded[:lo] + recorded[hi:]):
                    moved = True
                    idx = min(idx, len(spans) - chunk)
                else:
                    idx -= 1
            if not moved:
                chunk //= 2

        pos = 0
        while pos < len(recorded) and attempts < cls.SHRINK_ATTEMPTS:
            cur = recorded[pos]
            if cur > 0:
                c0 = list(recorded)
                c0[pos] = 0
                if not accept(c0) and cur > 1:
                    ch = list(recorded)
                    ch[pos] = cur // 2
                    accept(ch)
            pos += 1

        return reason, trace, case_name

    @classmethod
    def iter_cases(
        cls,
        scenario: str,
        machine_cls: type[ScenarioMachine],
        config: RunConfig,
        *,
        progress: Callable[[str], None] | None = None,
    ) -> Iterator[CaseResult]:
        steps = machine_cls.STEPS if config.steps is None else config.steps
        indices = (
            range(config.cases) if config.case is None else (config.case,)
        )
        shrunk_once = False
        for idx in indices:
            if progress is not None:
                progress(f"case {idx}")
            tc = ChoiceStream(seed=cls._case_seed(config.seed, scenario, idx))
            reason, trace, case_name = cls._exec_trace(machine_cls, tc, steps)
            if reason is None:
                yield CaseResult(case_name)
                continue
            if not shrunk_once:
                shrunk_once = True
                if progress is not None:
                    progress("shrinking")
                reason, trace, case_name = cls._shrink(
                    machine_cls, tc, reason, trace, case_name, steps
                )
            yield CaseResult(
                case_name,
                Failure(scenario, case_name, reason, tuple(trace), idx),
            )

    @classmethod
    def run(
        cls,
        scenario: str,
        machine_cls: type[ScenarioMachine],
        config: RunConfig,
        *,
        progress: Callable[[str], None] | None = None,
    ) -> Failure | None:
        for res in cls.iter_cases(
            scenario, machine_cls, config, progress=progress
        ):
            if res.failure is not None:
                return res.failure
        return None
