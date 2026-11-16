.. SPDX-License-Identifier: GPL-2.0

Qualcomm Iris video driver
==========================

The Qualcomm Iris video driver implements the following driver-specific
control.

Driver-specific Controls
------------------------

``V4L2_CID_QCOM_MBR_RATE_CONTROL (boolean)``
    MBR Rate Control is a VBR Rate Control mode optimized for
    surveillance video content, which has high temporal correlation
    due to static camera positions. This Rate Control smartly identifies
    key-frames in the scene, and allocates more bits to them to improve
    the coding efficiency by taking advantage of high temporal
    correlation in surveillance videos.

    .. flat-table::
        :header-rows:  0
        :stub-columns: 0
        :widths:       1 4

        * - ``0``
          - MBR Rate Control is disabled (default).
        * - ``1``
          - MBR Rate Control is enabled.
