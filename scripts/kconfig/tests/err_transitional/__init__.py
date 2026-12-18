# SPDX-License-Identifier: GPL-2.0
"""
Test that transitional symbols with invalid properties are rejected.

Transitional symbols should only have help sections. 'depends on' should
cause a warning. Any other properties (default, select, etc.) should cause
a parser error.
"""

def test(conf):
    # This should fail with exit code 1 due to invalid transitional symbol
    assert conf.olddefconfig() == 1

    # Check that the error message is about transitional symbols
    assert conf.stderr_contains('expected_stderr')
