/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * MediaTek AI Engine (AIE) V4L2 control definitions
 *
 * Copyright (c) 2020 MediaTek Inc.
 * Author: Fish Wu <fish.wu@mediatek.com>
 */

#ifndef __UAPI_MTK_AIE_V4L2_CONTROLS_H__
#define __UAPI_MTK_AIE_V4L2_CONTROLS_H__

#include <linux/types.h>
#include <linux/v4l2-controls.h>

/*
 * The base for the MediaTek AIE driver controls.
 * We reserve 16 controls for this driver.
 */
#define V4L2_CID_USER_MTK_FD_BASE	(V4L2_CID_USER_BASE + 0x1fd0)

/*
 * V4L2_CID_MTK_AIE_INIT: &struct v4l2_mtk_aie_init, set once before streaming.
 * V4L2_CID_MTK_AIE_PARAM: &struct v4l2_mtk_aie_param, set per request.
 *
 * Both are compound U32 controls; the payload is the structure itself.
 */
#define V4L2_CID_MTK_AIE_INIT		(V4L2_CID_USER_MTK_FD_BASE + 1)
#define V4L2_CID_MTK_AIE_PARAM		(V4L2_CID_USER_MTK_FD_BASE + 2)

/* Maximum number of faces handled by the facial landmark engine per frame. */
#define V4L2_MTK_AIE_FLD_MAX_FACES	15

/**
 * enum v4l2_mtk_aie_mode - operation mode of the AIE
 * @V4L2_MTK_AIE_MODE_FD:	Face detection. Locates faces in the image.
 * @V4L2_MTK_AIE_MODE_ATTR:	Face attribute analysis (age, gender, race).
 * @V4L2_MTK_AIE_MODE_FLD:	Facial landmark detection. Uses the faces found
 *				by a previous face detection run.
 */
enum v4l2_mtk_aie_mode {
	V4L2_MTK_AIE_MODE_FD = 0,
	V4L2_MTK_AIE_MODE_ATTR = 1,
	V4L2_MTK_AIE_MODE_FLD = 2,
};

/**
 * enum v4l2_mtk_aie_rotation - rotation applied to the input image
 * @V4L2_MTK_AIE_ROT_0:		No rotation.
 * @V4L2_MTK_AIE_ROT_90:	90 degrees.
 * @V4L2_MTK_AIE_ROT_270:	270 degrees.
 * @V4L2_MTK_AIE_ROT_180:	180 degrees.
 *
 * Note that the numeric order is not monotonic; it matches the hardware
 * encoding.
 * TODO(owner): document the rotation direction.
 */
enum v4l2_mtk_aie_rotation {
	V4L2_MTK_AIE_ROT_0 = 0,
	V4L2_MTK_AIE_ROT_90 = 1,
	V4L2_MTK_AIE_ROT_270 = 2,
	V4L2_MTK_AIE_ROT_180 = 3,
};

/**
 * struct v4l2_mtk_aie_init - one-time engine setup
 * @max_img_width:	Largest source image width that will be queued, in
 *			pixels. Queued images larger than this are rejected.
 *			TODO(owner): document whether this is a hardware limit
 *			that the driver should enforce on its own.
 * @max_img_height:	Largest source image height, in pixels.
 * @pyramid_width:	Upper bound for the width of the first (largest) pyramid
 *			level, in pixels. Internal buffers are sized from this
 *			value, so it trades memory for the largest usable
 *			pyramid. Must be in the range 1 to 4096.
 * @pyramid_height:	Upper bound for the height of the first pyramid level,
 *			in pixels. Must be in the range 1 to 4096.
 * @feature_threshold:	Face detection score threshold. Only the lower 16 bits
 *			are used and are interpreted as a signed value.
 *			TODO(owner): document the meaning, range and default.
 *
 * The source image size is not part of this structure: it is taken from the
 * format set on the output queue, which the driver limits to 16x16 up to
 * 4096x4096 pixels.
 */
struct v4l2_mtk_aie_init {
	__u32 max_img_width;
	__u32 max_img_height;
	__u32 pyramid_width;
	__u32 pyramid_height;
	__s32 feature_threshold;
};

/**
 * struct v4l2_mtk_aie_roi - region of interest, in source image pixels
 * @x1: left edge (inclusive)
 * @y1: top edge (inclusive)
 * @x2: right edge (inclusive)
 * @y2: bottom edge (inclusive)
 */
struct v4l2_mtk_aie_roi {
	__u32 x1;
	__u32 y1;
	__u32 x2;
	__u32 y2;
};

/**
 * struct v4l2_mtk_aie_padding - padding added around the (cropped) source
 * @left:	pixels added on the left
 * @right:	pixels added on the right
 * @down:	pixels added at the bottom
 * @up:		pixels added at the top
 *
 * TODO(owner): document the fill value and when padding is useful.
 */
struct v4l2_mtk_aie_padding {
	__u32 left;
	__u32 right;
	__u32 down;
	__u32 up;
};

/**
 * struct v4l2_mtk_aie_fld_face - one face for facial landmark detection
 * @crop_x1:	left edge of the face box, in source image pixels
 * @crop_y1:	top edge of the face box
 * @crop_x2:	right edge of the face box
 * @crop_y2:	bottom edge of the face box
 * @rip:	rotation-in-plane of the face
 * @rop:	rotation-out-of-plane of the face
 *
 * TODO(owner): document the unit and range of @rip and @rop.
 */
struct v4l2_mtk_aie_fld_face {
	__u32 crop_x1;
	__u32 crop_y1;
	__u32 crop_x2;
	__u32 crop_y2;
	__u32 rip;
	__u32 rop;
};

/**
 * struct v4l2_mtk_aie_param - per-frame parameters
 * @mode:		One of &enum v4l2_mtk_aie_mode.
 * @src_img_fmt:	Hardware source format code.
 *			TODO(owner): the values are the hardware format
 *			codes, not V4L2 pixel formats; document the mapping.
 * @src_img_width:	Source image width in pixels. Must not exceed
 *			&v4l2_mtk_aie_init.max_img_width.
 * @src_img_height:	Source image height in pixels. Must not exceed
 *			&v4l2_mtk_aie_init.max_img_height.
 * @src_img_stride:	Source image line stride in bytes.
 * @pyramid_base_width:	Width of the first pyramid level, in pixels. 0 selects
 *			the width from &v4l2_mtk_aie_init and three pyramid
 *			levels. Otherwise it must not exceed
 *			&v4l2_mtk_aie_init.pyramid_width. Face detection mode
 *			only.
 * @pyramid_base_height: Height of the first pyramid level, in pixels. Must not
 *			exceed &v4l2_mtk_aie_init.pyramid_height. Face detection
 *			mode only.
 * @number_of_pyramid:	Number of pyramid levels, 1 to 3. Face detection runs
 *			on a scaled-down copy of the image per level so that
 *			faces of different sizes can be found. Used only when
 *			@pyramid_base_width is not 0. Face detection mode only.
 *			TODO(owner): confirm the scaling factor between levels.
 * @rotate_degree:	One of &enum v4l2_mtk_aie_rotation.
 * @en_roi:		Non-zero to crop the source image to @src_roi.
 * @src_roi:		Region of interest, used when @en_roi is set. It must lie
 *			inside the source image and x1 <= x2, y1 <= y2.
 * @en_padding:		Non-zero to add @src_padding around the source.
 * @src_padding:	Padding, used when @en_padding is set.
 * @freq_level:		Requested performance level, 0 being the lowest.
 *			The hardware trades frame rate for power with this
 *			value.
 * @fld_face_num:	Number of valid entries in @fld_input, 1 to
 *			%V4L2_MTK_AIE_FLD_MAX_FACES. Facial landmark mode only.
 * @fld_input:		Faces to analyse. Facial landmark mode only.
 */
struct v4l2_mtk_aie_param {
	__u32 mode;
	__u32 src_img_fmt;
	__u32 src_img_width;
	__u32 src_img_height;
	__u32 src_img_stride;
	__u32 pyramid_base_width;
	__u32 pyramid_base_height;
	__u32 number_of_pyramid;
	__u32 rotate_degree;
	__s32 en_roi;
	struct v4l2_mtk_aie_roi src_roi;
	__s32 en_padding;
	struct v4l2_mtk_aie_padding src_padding;
	__u32 freq_level;
	__u32 fld_face_num;
	struct v4l2_mtk_aie_fld_face fld_input[V4L2_MTK_AIE_FLD_MAX_FACES];
};

/* Face detection results. */
#define V4L2_MTK_AIE_FD_MAX_FACES	1024
#define V4L2_MTK_AIE_FD_PYRAMIDS	3

/**
 * struct v4l2_mtk_aie_face - one detected face
 * @x0:		left edge of the face box
 * @y0:		top edge of the face box
 * @x1:		right edge of the face box
 * @y1:		bottom edge of the face box
 * @score:	detection score
 * @rop_score:	rotation-out-of-plane scores
 * @rip_score:	rotation-in-plane scores
 * @result_index: raw hardware result index
 * @anchor_index: raw hardware anchor index
 *
 * The box coordinates are in the coordinate system of the pyramid level the
 * face was found in.
 * TODO(owner): document the unit and origin of the coordinates, the meaning of
 * the scores and of the two indices.
 */
struct v4l2_mtk_aie_face {
	__u16 x0;
	__u16 y0;
	__u16 x1;
	__u16 y1;
	__s16 score;
	__s16 rop_score[3];
	__s16 rip_score[7];
	__u16 result_index;
	__u16 anchor_index;
};

/**
 * struct v4l2_mtk_aie_fd_result - face detection result
 * @num_faces:	number of valid entries in @faces for each pyramid level
 * @faces:	detected faces, indexed by pyramid level and then by face
 * @reserved:	pad to a 4 byte boundary, must be 0
 */
struct v4l2_mtk_aie_fd_result {
	__u16 num_faces[V4L2_MTK_AIE_FD_PYRAMIDS];
	__u16 reserved;
	struct v4l2_mtk_aie_face faces[V4L2_MTK_AIE_FD_PYRAMIDS][V4L2_MTK_AIE_FD_MAX_FACES];
};

/**
 * struct v4l2_mtk_aie_attr_result - face attribute result
 * @age:	raw age result
 * @gender:	raw gender result
 * @is_indian:	raw "is indian" result
 * @race:	raw race result
 * @reserved:	pad to a 4 byte boundary, must be 0
 *
 * The values are raw hardware outputs, one entry per output channel.
 * TODO(owner): document the channels of each value and how to interpret them.
 */
struct v4l2_mtk_aie_attr_result {
	__s16 age[2];
	__s16 gender[2];
	__s16 is_indian[2];
	__s16 race[3];
	__u16 reserved;
};

#define V4L2_MTK_AIE_FLD_LANDMARKS	11

/**
 * struct v4l2_mtk_aie_fld_point - one facial landmark
 * @x: horizontal position
 * @y: vertical position
 */
struct v4l2_mtk_aie_fld_point {
	__u16 x;
	__u16 y;
};

/**
 * struct v4l2_mtk_aie_fld_result - landmarks of one face
 * @landmark:	the landmarks
 * @rip:	rotation-in-plane of the face
 * @rop:	rotation-out-of-plane of the face
 * @confidence:	confidence of the result
 * @blink_score: eye blink score
 *
 * TODO(owner): document which points the landmarks are and the unit and range
 * of the remaining values.
 */
struct v4l2_mtk_aie_fld_result {
	struct v4l2_mtk_aie_fld_point landmark[V4L2_MTK_AIE_FLD_LANDMARKS];
	__u16 rip;
	__u16 rop;
	__u16 confidence;
	__s16 blink_score;
};

/**
 * struct v4l2_mtk_aie_result - contents of a %V4L2_META_FMT_MTFD_RESULT buffer
 * @fd:		valid after a face detection run
 * @attr:	valid after a face attribute run
 * @fld:	valid after a facial landmark run, one entry for each of the
 *		&v4l2_mtk_aie_param.fld_face_num faces
 *
 * The hardware works in one mode at a time, so the result of the mode set in
 * the request is the only valid member. The other members are not meaningful.
 */
struct v4l2_mtk_aie_result {
	union {
		struct v4l2_mtk_aie_fd_result fd;
		struct v4l2_mtk_aie_attr_result attr;
		struct v4l2_mtk_aie_fld_result fld[V4L2_MTK_AIE_FLD_MAX_FACES];
	};
};

#endif /* __UAPI_MTK_AIE_V4L2_CONTROLS_H__ */
