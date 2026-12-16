.. SPDX-License-Identifier: GPL-2.0
.. c:namespace:: V4L

.. _v4l2-meta-fmt-mtk-aie:

*******************************************
V4L2_META_FMT_MTFD_RESULT ('MTfd')
*******************************************

MediaTek AI Engine Results
==========================

The MediaTek AI Engine (AIE) is a hardware accelerator for face detection,
facial landmark detection and face attribute analysis. The driver exposes it
as a memory-to-memory device: the image to analyse is queued on the output
queue and the result is returned on the capture queue as metadata.

The capture buffer must be at least ``sizeof(struct v4l2_mtk_aie_result)``
bytes, as reported by the ``V4L2_META_FMT_MTFD_RESULT`` metadata format. The
buffer contains a single instance of that structure, defined in
``linux/mtk_aie_v4l2_controls.h``.

Because the hardware works in one operation mode at a time, only the member
of the union corresponding to the mode of the run is filled in. The other
members are not meaningful.

.. code-block:: c

	struct v4l2_mtk_aie_result *result = (struct v4l2_mtk_aie_result *)buffer;

Requests and parameters
=======================

The driver uses the media request API. The per-frame parameters are carried
by two request controls, defined in ``linux/mtk_aie_v4l2_controls.h``:

``V4L2_CID_MTK_AIE_INIT``
	One-time engine setup, a ``struct v4l2_mtk_aie_init``. It bounds the
	pyramid size and sets the face detection threshold. It is a compound
	U32 control, so it is set with :c:func:`VIDIOC_S_EXT_CTRLS` and takes
	effect when streaming starts, not per request.

``V4L2_CID_MTK_AIE_PARAM``
	Per-frame parameters, a ``struct v4l2_mtk_aie_param``. It selects the
	operation mode and, for face detection, the region of interest,
	rotation, padding and pyramid layout.

Both are ``V4L2_CTRL_TYPE_U32`` compound controls, so the payload is passed
in ``v4l2_ext_control.string``.

A typical userspace sequence is:

1. Allocate a request with ``MEDIA_IOC_REQUEST_ALLOC``.
2. Queue the output (image) buffer with ``VIDIOC_QBUF``, passing the
   request file descriptor. The capture buffer is queued normally.
3. Set ``V4L2_CID_MTK_AIE_PARAM`` on the request with ``VIDIOC_S_EXT_CTRLS``
   and ``V4L2_CTRL_WHICH_REQUEST_VAL``.
4. Queue the request with ``MEDIA_REQUEST_IOC_QUEUE``.
5. Wait for the buffers to be dequeued with ``VIDIOC_DQBUF``; the request is
   completed once all its buffers are done.

The source image format, width, height and stride are not part of the
controls; they are taken from the format negotiated on the output queue with
:c:func:`VIDIOC_S_FMT`.

Face detection results
======================

When the request runs in ``V4L2_MTK_AIE_MODE_FD``, ``result->fd`` is valid.
``num_faces[level]`` is the number of faces found on pyramid level
``level``, and the first ``num_faces[level]`` entries of
``faces[level]`` describe them. The bounding box is in the coordinate
system of that pyramid level.

Face attribute results
======================

When the request runs in ``V4L2_MTK_AIE_MODE_ATTR``, ``result->attr`` is
valid. It holds the raw hardware output of the age, gender, race and
"is indian" channels.

Facial landmark results
=======================

When the request runs in ``V4L2_MTK_AIE_MODE_FLD``, ``result->fld`` is
valid. The driver reports ``V4L2_MTK_AIE_FLD_LANDMARKS`` landmark positions
for each of the faces passed in ``v4l2_mtk_aie_param.fld_input``, together
with a blink score and a confidence value.
