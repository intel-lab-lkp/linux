.. SPDX-License-Identifier: GPL-2.0

.. _mtk-aie-driver:

====================================
MediaTek AI Engine (AIE) driver
====================================

The AIE is a hardware accelerator found in the MT8188 SoC that performs
face detection, facial landmark detection and face attribute analysis.

The ``mtk-aie`` driver exposes the AIE as a V4L2 memory-to-memory device.
It is a video node, not a sub-device: the driver creates a media device
with the two queues of the mem2mem device only. The graph contains a single
video node with an output queue (the image to analyse) and a metadata
capture queue (the result), and no external entity.

Output queue
	Accepts raw images up to 4096x4096 pixels in ``V4L2_PIX_FMT_NV12``,
	``V4L2_PIX_FMT_NV12M``, ``V4L2_PIX_FMT_NV16M``, ``V4L2_PIX_FMT_NV61M``,
	``V4L2_PIX_FMT_YUYV``, ``V4L2_PIX_FMT_YVYU``, ``V4L2_PIX_FMT_UYVY``,
	``V4L2_PIX_FMT_VYUY`` or ``V4L2_PIX_FMT_GREY``.

Capture queue
	Metadata of format ``V4L2_META_FMT_MTFD_RESULT``. See
	:ref:`v4l2-meta-fmt-mtk-aie` for the layout of the result buffer.

The device is driven with the media request API. The parameters of a frame
are attached to its request, so several frames can be in flight with
different parameters. See :ref:`v4l2-meta-fmt-mtk-aie` for the control
identifiers and the userspace sequence.

The driver implements three operation modes, selected per request through
``V4L2_CID_MTK_AIE_PARAM``:

Face detection (``V4L2_MTK_AIE_MODE_FD``)
	Locates faces in the image. The image is rescaled into one to three
	pyramid levels so that faces of different sizes are found; the result
	reports the faces per level.

Face attribute analysis (``V4L2_MTK_AIE_MODE_ATTR``)
	Classifies a face and reports age, gender, race and an "is indian"
	result. The engine reports one value per output channel; the region of
	interest, padding and rotation are honoured here too, and only the
	pyramid layout is specific to face detection.

Facial landmark detection (``V4L2_MTK_AIE_MODE_FLD``)
	Locates eleven landmarks on each of the faces found by a previous face
	detection run. The faces are passed in ``v4l2_mtk_aie_param.fld_input``.
	This mode is available only on hardware variants that support it.

Test tools
==========

The driver can be exercised with a small userspace program that sets
``V4L2_CID_MTK_AIE_INIT``, queues a raw image and a metadata buffer in a
request and prints the faces that come back. No such program is shipped
with the kernel.
