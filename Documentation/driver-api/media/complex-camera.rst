.. SPDX-License-Identifier: GPL-2.0

.. _media_writing_complex_camera_drivers:

Writing drivers for complex cameras
===================================

Complex cameras are devices that combine camera sensors, transmitters,
receivers, processing elements and DMA engines in ways that require control of
those elements individually from userspace.

Prime examples of such devices are "MIPI cameras" found in most phones and in
many laptops, where a raw camera sensor is connected to an SoC over MIPI CSI-2,
with the camera sensor, the CSI-2 receiver and the ISP controlled directly from
userspace. Such system where all the components are controlled by a firmware
that exposes a high-level, webcam-like API are not considered complex cameras.

Complex cameras use the Media Controller and V4L2 userspace APIs. While those
APIs are standardized, their broad scope provide lots of freedom for drivers to
expose features to applications. This has historically led to drivers exposing
identical features in very different ways, increasing complexity for userspace.
This document defines what API elements drivers for complex cameras should
expose to userspace.


Architecture
------------

Complex cameras are made of at least one inline processing pipeline and zero or
more offline processing pipelines. The inline pipelines contain at least one
camera sensor, one receiver and one DMA engine, and may include other elements
such as serializers, deserializers or inline ISPs. The offline pipelines
typically contain processing elements such as memory-to-memory ISPs and their
associated DMA engines.

Each pipeline shall be exposed to userspace using the Media Controller API as
one media graph. All media entities in the graph that require software control
shall be exposed to userspace using the V4L2 video device API for DMA engines,
and the V4L2 subdevice API for all other entities.

Camera sensor drivers shall implement the API described in
:ref:`media_using_camera_sensor_drivers`.

ISP drivers, for both inline and memory-to-memory ISPs, shall expose parameters
and statistics using the :ref:`v4l2_isp_parameters_statistics_api`. They shall
not expose ISP parameters through V4L2 controls, and shall not implement ISP
control algorithms such as auto-exposure or auto-white balance within the
kernel.

Video devices shall report the `V4L2_CAP_IO_MC` device capability (see
:ref:`VIDIOC_QUERYCAP`). In accordance to the principles of MC-centric drivers,
video devices shall not control other entities in the pipeline.


Open-source userspace requirements
----------------------------------

Any addition to the Media Controller or V4L2 userspace API, regardless of its
nature (new or extensions to IOCTLs, new controls or events, new ISP parameters
or statistics formats, new media graph topologies, ...), requires a
corresponding open-source userspace implementation in a suitable upstream
project. That implementation must have been reviewed by the project and be
ready for merging.

Historically, proving the design of V4L2 userspace API extensions only required
a test implementation in userspace, usually in the `media-ctl` or `v4l2-ctl`
tools and in `v4l2-compliance`. Over the years, it became clear that test tools
only guaranteed suitability of the APIs for test tools, not for real world use
cases. This has led to APIs that were cumbersome to use in userspace, or too
specific to a particular use case. Proper review and validation of APIs
therefore requires a userspace implementation in a real project.

Furthermore, maintaining kernel drivers requires an open-source userspace
implementation to test changes and debug problems. As drivers need to be
maintained in the long term, that implementation must provide quality and
support guarantees that are not compatible with a one-off test project, or a
vendor fork of a project. The userspace implementation must therefore be part
of a suitable upstream project, and have been reviewed and ready for merging by
project maintainers.

For complex cameras, a suitable userspace project is
`libcamera <https://libcamera.org>`_.
