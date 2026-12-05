.. SPDX-License-Identifier: GFDL-1.1-no-invariants-or-later
.. c:namespace:: V4L

.. _V4L2-PIX-FMT-SRGGB24:
.. _v4l2-pix-fmt-sbggr24:
.. _v4l2-pix-fmt-sgbrg24:
.. _v4l2-pix-fmt-sgrbg24:

***************************************************************************************************************************
V4L2_PIX_FMT_SBGGR24 ('BG24'), V4L2_PIX_FMT_SGBRG24 ('GB24'), V4L2_PIX_FMT_SGRBG24 ('GR24'), V4L2_PIX_FMT_SRGGB24 ('RG24'),
***************************************************************************************************************************


====================
24-bit Bayer formats
====================


Description
===========

These four pixel formats are raw sRGB / Bayer formats with 24 bits per sample.
Each sample is stored in a 32-bit word, with 8 unused high bits filled with
zeros. Each n-pixel row contains n/2 green samples and n/2 blue or red samples,
with alternating red and blue rows. Bytes are stored in memory in little endian
order. They are conventionally described as GRGR... BGBG..., RGRG... GBGB...,
etc. Below is an example of a small V4L2_PIX_FMT_SBGGR24 image:

**Byte Order.**
Each cell is one byte, the 8 most significant bits in the high bytes are 0.

.. flat-table::
    :header-rows:  0
    :stub-columns: 0

    * - start + 0:
      - B\ :sub:`00`
      - B\ :sub:`00`
      - B\ :sub:`00`
      - B\ :sub:`00`
      - G\ :sub:`01`
      - G\ :sub:`01`
      - G\ :sub:`01`
      - G\ :sub:`01`
      - B\ :sub:`02`
      - B\ :sub:`02`
      - B\ :sub:`02`
      - B\ :sub:`02`
      - G\ :sub:`03`
      - G\ :sub:`03`
      - G\ :sub:`03`
      - G\ :sub:`03`
    * - start + 16:
      - G\ :sub:`10`
      - G\ :sub:`10`
      - G\ :sub:`10`
      - G\ :sub:`10`
      - R\ :sub:`11`
      - R\ :sub:`11`
      - R\ :sub:`11`
      - R\ :sub:`11`
      - G\ :sub:`12`
      - G\ :sub:`12`
      - G\ :sub:`12`
      - G\ :sub:`12`
      - R\ :sub:`13`
      - R\ :sub:`13`
      - R\ :sub:`13`
      - R\ :sub:`13`
    * - start + 32:
      - B\ :sub:`20`
      - B\ :sub:`20`
      - B\ :sub:`20`
      - B\ :sub:`20`
      - G\ :sub:`21`
      - G\ :sub:`21`
      - G\ :sub:`21`
      - G\ :sub:`21`
      - B\ :sub:`22`
      - B\ :sub:`22`
      - B\ :sub:`22`
      - B\ :sub:`22`
      - G\ :sub:`23`
      - G\ :sub:`23`
      - G\ :sub:`23`
      - G\ :sub:`23`
    * - start + 48:
      - G\ :sub:`30`
      - G\ :sub:`30`
      - G\ :sub:`30`
      - G\ :sub:`30`
      - R\ :sub:`31`
      - R\ :sub:`31`
      - R\ :sub:`31`
      - R\ :sub:`31`
      - G\ :sub:`32`
      - G\ :sub:`32`
      - G\ :sub:`32`
      - G\ :sub:`32`
      - R\ :sub:`33`
      - R\ :sub:`33`
      - R\ :sub:`33`
      - R\ :sub:`33`
