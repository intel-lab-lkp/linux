# SPDX-License-Identifier: GPL-2.0

import contextlib
import json as _json
import math
import os
import re
import select
import signal
import socket
import subprocess
import time


class CmdInitFailure(Exception):
    """ Command failed to start. Only raised by bkg(). """
    def __init__(self, msg, cmd_obj):
        super().__init__(msg + "\n" + repr(cmd_obj))
        self.cmd = cmd_obj


class CmdExitFailure(Exception):
    """ Command failed (returned non-zero exit code). """
    def __init__(self, msg, cmd_obj):
        super().__init__(msg + "\n" + repr(cmd_obj))
        self.cmd = cmd_obj


class CmdExitZeroFailure(CmdExitFailure):
    """ Command succeeded (returned zero exit code), but expected failure. """


def _poll_timeout_ms(timeout):
    """Convert a timeout in seconds to poll()'s milliseconds.

    None waits forever. poll() takes a negative timeout as forever too,
    where select() raised, and overflows past INT_MAX milliseconds: refuse
    both. Also lets cmd() check a timeout before spawning its command.
    """
    if timeout is None:
        return None
    if (not 0 <= timeout or not math.isfinite(timeout) or
            math.ceil(timeout * 1000) > 2**31 - 1):
        raise ValueError(f"timeout must be between 0 and "
                         f"{(2**31 - 1) / 1000}s, not {timeout}")
    return timeout * 1000


def fd_read_timeout(fd, timeout):
    timeout_ms = _poll_timeout_ms(timeout)
    # poll(), not select(): select() rejects FDs >= FD_SETSIZE.
    poller = select.poll()
    poller.register(fd, select.POLLIN)
    if poller.poll(timeout_ms):
        return os.read(fd, 1024)
    raise TimeoutError("Timeout waiting for fd read")


class cmd:
    """
    Execute a command on local or remote host.

    @shell defaults to false, and class will try to split @comm into a list
    if it's a string with spaces.

    Use bkg() instead to run a command in the background.
    """
    def __init__(self, comm, shell=None, fail=True, expect_fail=False, ns=None,
                 background=False, host=None, timeout=20, ksft_ready=None,
                 ksft_wait=None):
        if ns:
            if hasattr(ns, 'user_ns_path'):
                comm = (f'nsenter --user={ns.user_ns_path} '
                        f'--net={ns.net_ns_path} --setuid=0 --setgid=0 -- '
                        + comm)
            else:
                comm = f'ip netns exec {ns} ' + comm

        self.stdout = None
        self.stderr = None
        self.ret = None
        self.ksft_term_fd = None
        self._own_pgrp = False

        self.host = host
        self.comm = comm

        if host:
            self.proc = host.cmd(comm)
        else:
            # If user doesn't explicitly request shell try to avoid it.
            if shell is None and isinstance(comm, str) and ' ' in comm:
                comm = comm.split()

            # ksft_wait lets us wait for the background process to fully start,
            # we pass an FD to the child process, and wait for it to write back.
            # Similarly term_fd tells child it's time to exit.
            pass_fds = []
            env = os.environ.copy()
            # Before spawning: fd_read_timeout() would refuse it only after.
            _poll_timeout_ms(ksft_wait)
            if ksft_wait is not None:
                wait_fd, self.ksft_term_fd = os.pipe()
                pass_fds.append(wait_fd)
                env["KSFT_WAIT_FD"]  = str(wait_fd)
                ksft_ready = True  # ksft_wait implies ready
            if ksft_ready is not None:
                rfd, ready_fd = os.pipe()
                pass_fds.append(ready_fd)
                env["KSFT_READY_FD"] = str(ready_fd)

            # A command that reports ready leads its own process group, so
            # that _reap_unready() and _kill_leftovers() can stop what it
            # started too. Terminal signals then no longer reach it: on
            # Ctrl-C, KeyboardInterrupt here leads to the same cleanup.
            self._own_pgrp = ksft_ready is not None
            self.proc = subprocess.Popen(comm, shell=shell, stdout=subprocess.PIPE,
                                         stderr=subprocess.PIPE, pass_fds=pass_fds,
                                         env=env,
                                         start_new_session=self._own_pgrp)
            if ksft_wait is not None:
                os.close(wait_fd)
            if ksft_ready is not None:
                os.close(ready_fd)
                timed_out = False
                try:
                    msg = fd_read_timeout(rfd, ksft_wait)
                except TimeoutError:
                    msg = None
                    timed_out = True
                except BaseException:
                    # Interrupted: stop the command, then let the
                    # interruption, not any cleanup failure, propagate.
                    self._cleanup_quietly(self._reap_unready, kill=True)
                    raise
                finally:
                    os.close(rfd)
                if not msg:
                    self._reap_unready(kill=timed_out)
                    raise CmdInitFailure("Did not receive ready message", self)
        if not background:
            self.process(terminate=False, fail=fail, expect_fail=expect_fail,
                         timeout=timeout)

    def _drain_until_exit(self, bufs, timeout):
        """Read the command's output into bufs until it exits.

        Reading keeps a command that writes while shutting down from
        blocking on a full pipe. Returns False if the command is still
        running after timeout seconds.
        """
        fds = {self.proc.stdout.fileno(): bufs[0],
               self.proc.stderr.fileno(): bufs[1]}
        poller = select.poll()
        for fd in fds:
            poller.register(fd, select.POLLIN)
        deadline = time.monotonic() + timeout
        while self.proc.poll() is None:
            left = deadline - time.monotonic()
            if left <= 0:
                return False
            if not fds:
                # Both pipes are at EOF: nothing left to drain.
                try:
                    self.proc.wait(timeout=left)
                except subprocess.TimeoutExpired:
                    return False
                break
            # Poll the exit status at least every 100ms: descendants can
            # keep the pipes open, and quiet, after the command exits.
            for fd, _ in poller.poll(min(left, 0.1) * 1000):
                data = os.read(fd, 65536)
                if data:
                    fds[fd].append(data)
                else:
                    poller.unregister(fd)
                    del fds[fd]
        return True

    def _cleanup_quietly(self, func, *args, **kwargs):
        """Run a cleanup step while an exception is propagating.

        Report a failure instead of raising it, which would replace that
        exception. A second interruption still propagates.
        """
        try:
            func(*args, **kwargs)
        except Exception as e:
            print(f"# Warning: cleanup of {self.comm!r} failed: "
                  f"{type(e).__name__}: {e}")

    @contextlib.contextmanager
    def _killed_on_interrupt(self):
        """Guard a wait for the command to exit.

        If the wait ends in an exception, KeyboardInterrupt say, SIGKILL
        the process group the command leads: terminal signals do not reach
        it, so it and what it started would run on. The exception stays
        the one raised.
        """
        try:
            yield
        except BaseException:
            self._cleanup_quietly(self._kill_leftovers)
            raise

    def _kill_leftovers(self):
        """SIGKILL what is left of the process group the command leads."""
        if not self._own_pgrp:
            return
        self._kill_group(signal.SIGKILL)
        if self.proc.returncode is None:
            try:
                self.proc.wait(timeout=1)
            except subprocess.TimeoutExpired:
                pass
        self.proc.stdout.close()
        self.proc.stderr.close()
        # Only now: EOF on the ksft_wait pipe lets a command go on.
        if self.ksft_term_fd:
            os.close(self.ksft_term_fd)
            self.ksft_term_fd = None

    def _kill_group(self, sig):
        """Signal the process group the command leads.

        The group outlives the command while any of its descendants are
        left in it, so this reaches them after the command is reaped too.
        """
        try:
            os.killpg(self.proc.pid, sig)
        except ProcessLookupError:
            pass

    def _reap_unready(self, kill):
        """Stop and reap a local command that did not report ready.

        A command that closed the ready FD gets SIGTERM, as before, and a
        grace period to exit, with its output drained meanwhile. One that
        never answered gets SIGKILL, since it may ignore SIGTERM, as does
        one still running after the grace period. The signals go to the
        command's whole process group, and whatever is left of the group
        once the command is gone gets SIGKILL, so that a wrapper's workers
        do not outlive it. Wait for the command itself rather than for EOF
        on its output: a shell's descendants can keep its stdout/stderr
        pipes open after it exits, so take only the output that is there.

        Close the ksft_wait pipe only once all that is done: ksft_wait()
        takes EOF on it as leave to go on, so closing it first lets a
        command that is still running resume.
        """
        out, err = [], []
        with self._killed_on_interrupt():
            if self.proc.poll() is None:
                self._kill_group(signal.SIGKILL if kill else signal.SIGTERM)
                self._drain_until_exit((out, err), timeout=1)
            self._collect_reaped(out, err)

    def _reap_cancelled(self, terminate, timeout):
        """Stop and reap a local command whose bkg() was cancelled.

        Ask the command to exit as a normal exit would, through the
        ksft_wait pipe or with SIGTERM to its group, and wait for it, not
        for EOF: what it started may hold its pipes open. Then SIGKILL the
        rest of its group, as _reap_unready() does.
        """
        if self.ksft_term_fd:
            try:
                os.write(self.ksft_term_fd, b"1")
            except BrokenPipeError:
                pass
        out, err = [], []
        with self._killed_on_interrupt():
            if self.proc.poll() is None:
                if terminate:
                    self._kill_group(signal.SIGTERM)
                # None waits forever elsewhere; cleanup must end. Not
                # "timeout or 1", which would change an explicit 0.
                self._drain_until_exit((out, err),
                                       timeout=1 if timeout is None
                                       else timeout)
            self._collect_reaped(out, err)

    def _collect_reaped(self, out, err):
        """SIGKILL the command's group, reap it and keep its output.

        out and err hold output drained so far.
        """
        self._kill_group(signal.SIGKILL)
        # A command stuck in the kernel does not die even then: give up
        # on it rather than hang, leaving ret unset.
        try:
            self.proc.wait(timeout=1)
        except subprocess.TimeoutExpired:
            pass
        try:
            stdout, stderr = self.proc.communicate(timeout=1)
        except subprocess.TimeoutExpired as e:
            stdout, stderr = e.stdout or b"", e.stderr or b""
        stdout = b"".join(out) + stdout
        stderr = b"".join(err) + stderr
        self.stdout = stdout.decode("utf-8", "replace")
        self.stderr = stderr.decode("utf-8", "replace")
        self.proc.stdout.close()
        self.proc.stderr.close()
        self.ret = self.proc.returncode
        if self.ksft_term_fd:
            os.close(self.ksft_term_fd)
            self.ksft_term_fd = None

    def _process_terminate(self, terminate, timeout):
        if terminate:
            if self._own_pgrp:
                self._kill_group(signal.SIGTERM)
            else:
                self.proc.terminate()
        stdout, stderr = self.proc.communicate(timeout=timeout)
        self.stdout = stdout.decode("utf-8")
        self.stderr = stderr.decode("utf-8")
        self.proc.stdout.close()
        self.proc.stderr.close()
        self.ret = self.proc.returncode

        return stdout, stderr

    def process(self, terminate=True, fail=None, expect_fail=False, timeout=20):
        if fail is None:
            fail = not terminate

        with self._killed_on_interrupt():
            if self.ksft_term_fd:
                os.write(self.ksft_term_fd, b"1")
            stdout, stderr = self._process_terminate(terminate=terminate,
                                                     timeout=timeout)

        # Fail on unexpected test failure if fail.
        # Fail on unexpected test success if expect_fail.
        # Fail on negative returncode if either:
        # Set by subprocess on crash or signal, this is never expected failure.
        if (self.proc.returncode != 0 and fail or
            (self.proc.returncode < 0 and expect_fail)):
            if len(stderr) > 0 and stderr[-1] == "\n":
                stderr = stderr[:-1]
            raise CmdExitFailure("Command failed", self)
        elif self.proc.returncode == 0 and expect_fail:
            raise CmdExitZeroFailure("Command succeeded (expected fail)", self)


    def __repr__(self):
        def str_fmt(name, s):
            name += ': '
            return (name + s.strip().replace('\n', '\n' + ' ' * len(name)))

        ret = "CMD"
        if self.host:
            ret += "[remote]"
        if self.ret is None:
            ret += f" (unterminated): {self.comm}\n"
        elif self.ret == 0:
            ret += f" (success): {self.comm}\n"
        else:
            ret += f": {self.comm}\n"
            ret += f"  EXIT: {self.ret}\n"
        if self.stdout:
            ret += str_fmt("  STDOUT", self.stdout) + "\n"
        if self.stderr:
            ret += str_fmt("  STDERR", self.stderr) + "\n"
        return ret.strip()


class bkg(cmd):
    """
    Run a command in the background.

    Examples usage:

    Run a command on remote host, and wait for it to finish.
    This is usually paired with wait_port_listen() to make sure
    the command has initialized:

        with bkg("socat ...", exit_wait=True, host=cfg.remote) as nc:
            ...

    Run a command and expect it to let us know that it's ready
    by writing to a special file descriptor passed via KSFT_READY_FD.
    Command will be terminated when we exit the context manager:

        with bkg("my_binary", ksft_wait=5):
    """
    def __init__(self, comm, shell=None, fail=None, expect_fail=None,
                 ns=None, host=None, exit_wait=False, ksft_ready=None,
                 ksft_wait=None, timeout=20):
        super().__init__(comm, background=True,
                         shell=shell, fail=fail, expect_fail=expect_fail,
                         ns=ns, host=host, ksft_ready=ksft_ready,
                         ksft_wait=ksft_wait)
        self.timeout = timeout
        self.terminate = not exit_wait and not ksft_wait
        self._exit_wait = exit_wait
        self.check_fail = fail
        self.expect_fail = expect_fail

        if shell and self.terminate:
            print("# Warning: combining shell and terminate is risky!")
            print("#          SIGTERM may not reach the child on zsh/ksh!")

    def __enter__(self):
        return self

    def __exit__(self, ex_type, ex_value, ex_tb):
        terminate = self.terminate
        # Force termination on exception, but only if bkg() didn't already exit
        # since forcing termination silences failures with fail=None
        if self.proc.poll() is None:
            terminate = terminate or (self._exit_wait and ex_type is not None)
        if ex_type is None:
            return self.process(terminate=terminate, fail=self.check_fail,
                                expect_fail=self.expect_fail,
                                timeout=self.timeout)
        # Cancelled, e.g. by Ctrl-C: stop the command and what it started,
        # without replacing the exception in flight.
        if self._own_pgrp:
            self._cleanup_quietly(self._reap_cancelled, terminate,
                                  self.timeout)
        else:
            self._cleanup_quietly(self.process, terminate=terminate,
                                  fail=self.check_fail,
                                  expect_fail=self.expect_fail,
                                  timeout=self.timeout)
        return None


GLOBAL_DEFER_QUEUE = []
GLOBAL_DEFER_ARMED = False


class defer:
    def __init__(self, func, *args, **kwargs):
        if not callable(func):
            raise Exception("defer created with un-callable object, did you call the function instead of passing its name?")

        self.func = func
        self.args = args
        self.kwargs = kwargs

        if not GLOBAL_DEFER_ARMED:
            raise Exception("defer queue not armed, did you use defer() outside of a test case?")
        self._queue = GLOBAL_DEFER_QUEUE
        self._queue.append(self)

    def __enter__(self):
        return self

    def __exit__(self, ex_type, ex_value, ex_tb):
        return self.exec()

    def exec_only(self):
        self.func(*self.args, **self.kwargs)

    def cancel(self):
        self._queue.remove(self)

    def exec(self):
        self.cancel()
        self.exec_only()


def tool(name, args, json=None, ns=None, host=None):
    cmd_str = name + ' '
    if json:
        if name == 'tc':
            cmd_str += '-json '
        else:
            cmd_str += '--json '
    cmd_str += args
    cmd_obj = cmd(cmd_str, ns=ns, host=host)
    if json:
        return _json.loads(cmd_obj.stdout)
    return cmd_obj


def bpftool(args, json=None, ns=None, host=None):
    return tool('bpftool', args, json=json, ns=ns, host=host)


def ip(args, json=None, ns=None, host=None):
    if ns:
        args = f'-netns {ns} ' + args
    return tool('ip', args, json=json, host=host)


def tc(args, json=None, ns=None, host=None):
    """ Helper to call tc with standard set of optional args. """
    if ns:
        args = f'-netns {ns} ' + args
    return tool('tc', args, json=json, host=host)


def ethtool(args, json=None, ns=None, host=None):
    return tool('ethtool', args, json=json, ns=ns, host=host)


def bpftrace(expr, json=None, ns=None, host=None, timeout=None):
    """
    Run bpftrace and return map data (if json=True).
    The output of bpftrace is inconvenient, so the helper converts
    to a dict indexed by map name, e.g.:
     {
       "@":     { ... },
       "@map2": { ... },
     }
    """
    cmd_arr = ['bpftrace']
    # Throw in --quiet if json, otherwise the output has two objects
    if json:
        cmd_arr += ['-f', 'json', '-q']
    if timeout:
        expr += ' interval:s:' + str(timeout) + ' { exit(); }'
        timeout += 20
    cmd_arr += ['-e', expr]
    cmd_obj = cmd(cmd_arr, ns=ns, host=host, shell=False, timeout=timeout)
    if json:
        # bpftrace prints objects as lines
        ret = {}
        for l in cmd_obj.stdout.split('\n'):
            if not l.strip():
                continue
            one = _json.loads(l)
            if one.get('type') != 'map':
                continue
            for k, v in one["data"].items():
                if k.startswith('@'):
                    k = k.lstrip('@')
                ret[k] = v
        return ret
    return cmd_obj


def rand_port(stype=socket.SOCK_STREAM):
    """
    Get a random unprivileged port.
    """
    return rand_ports(1, stype)[0]


def rand_ports(count, stype=socket.SOCK_STREAM):
    """
    Get a unique set of random unprivileged ports.
    """
    sockets = []
    ports = []

    try:
        for _ in range(count):
            s = socket.socket(socket.AF_INET6, stype)
            sockets.append(s)
            s.bind(("", 0))
            ports.append(s.getsockname()[1])
    finally:
        for s in sockets:
            s.close()

    return ports


def wait_port_listen(port, proto="tcp", ns=None, host=None, sleep=0.005, deadline=5):
    end = time.monotonic() + deadline

    pattern = f":{port:04X} .* "
    if proto == "tcp": # for tcp protocol additionally check the socket state
        pattern += "0A"
    pattern = re.compile(pattern)

    while True:
        data = cmd(f'cat /proc/net/{proto}*', ns=ns, host=host, shell=True).stdout
        for row in data.split("\n"):
            if pattern.search(row):
                return
        if time.monotonic() > end:
            raise Exception("Waiting for port listen timed out")
        time.sleep(sleep)


def _ctl_file_write(path, val):
    with open(path, "w", encoding="utf-8") as fp:
        fp.write(str(val))


def ctl_file_write(path, val):
    """
    Write @val to a control file - a sysctl, a sysfs attribute, configfs...
    and defer() restoring the old value, so needs a defer queue.

    Writing a value which is already set is skipped, there is nothing
    to restore in that case.
    """
    with open(path, "r", encoding="utf-8") as fp:
        old = fp.read().strip()
    if old == str(val):
        return

    _ctl_file_write(path, val)
    defer(_ctl_file_write, path, old)


def wait_file(fname, test_fn, sleep=0.005, deadline=5, encoding='utf-8'):
    """
    Wait for file contents on the local system to satisfy a condition.
    test_fn() should take one argument (file contents) and return whether
    condition is met.
    """
    end = time.monotonic() + deadline

    with open(fname, "r", encoding=encoding) as fp:
        while True:
            if test_fn(fp.read()):
                break
            fp.seek(0)
            if time.monotonic() > end:
                raise TimeoutError("Wait for file contents failed", fname)
            time.sleep(sleep)
