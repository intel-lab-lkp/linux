#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0

"""Unit tests for the GNU make jobserver helper."""

import errno
import os
import sys
import unittest

from unittest.mock import patch


SRC_DIR = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, os.path.join(SRC_DIR, "../lib/python"))

from jobserver import JobserverExec
from unittest_helper import run_unittest


class TestJobserverExec(unittest.TestCase):
    """Test jobserver error handling."""

    @patch.dict(os.environ, {"MAKEFLAGS": "--jobserver-auth=3,4"})
    @patch("jobserver.warn")
    @patch("jobserver.os.read", side_effect=OSError(errno.EIO, "I/O error"))
    @patch("jobserver.os.open", return_value=5)
    def test_read_error_without_claimed_jobs(self, mock_open, mock_read,
                                             mock_warn):
        """A first-read failure disables jobserver use without crashing."""
        jobserver = JobserverExec()

        jobserver.open()

        self.assertIsNone(jobserver.claim)
        mock_open.assert_called_once_with("/proc/self/fd/3",
                                          os.O_RDONLY | os.O_NONBLOCK)
        mock_read.assert_called_once_with(5, 8)
        mock_warn.assert_called_once()


if __name__ == "__main__":
    run_unittest(__file__)
