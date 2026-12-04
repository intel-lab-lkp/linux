/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Generic result type and helpers for sound APIs
 * that need to return an error code or a value of
 * a different type.
 *
 */

#ifndef __SOUND_RESULT_H
#define __SOUND_RESULT_H

enum snd_result_type {
	SND_RESULT_ERR,
	SND_RESULT_INT,
	SND_RESULT_UINT,
	SND_RESULT_PTR,
};

struct snd_result {
	enum snd_result_type type;
	union {
		int err;
		int i;
		unsigned int u;
		void *ptr;
	};
};

static inline struct snd_result snd_result_err(int err)
{
	return (struct snd_result) {
		.type = SND_RESULT_ERR,
		.err = err,
	};
}

static inline struct snd_result snd_result_int(int value)
{
	return (struct snd_result) {
		.type = SND_RESULT_INT,
		.i = value,
	};
}

static inline struct snd_result snd_result_uint(unsigned int value)
{
	return (struct snd_result) {
		.type = SND_RESULT_UINT,
		.u = value,
	};
}

static inline struct snd_result snd_result_ptr(void *value)
{
	return (struct snd_result) {
		.type = SND_RESULT_PTR,
		.ptr = value,
	};
}

#endif
