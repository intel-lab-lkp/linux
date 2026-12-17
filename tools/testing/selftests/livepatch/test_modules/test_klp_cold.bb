# SPDX-License-Identifier: GPL-2.0
#
# Basic block sections list for clang, see the Makefile.  Only the entry
# block stays in each function, and clang moves the other blocks into
# "<function>.cold".  The list uses the original format, which all clang
# versions that support the option read.
!test_klp_cold_func
!!0
!livepatch_test_klp_cold_func
!!0
