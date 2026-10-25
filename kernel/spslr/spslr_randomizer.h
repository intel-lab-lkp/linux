/* SPDX-License-Identifier: GPL-2.0 */

#ifndef SPSLR_RANDOMIZER_H
#define SPSLR_RANDOMIZER_H

#include "pinpoint.h"

/*
 * Randomize exactly one target.
 *
 * On success:
 *
 *     roffsets[original_field_index]
 *
 * contains that field's randomized byte offset.
 */
int spslr_randomize(const struct spslr_target *target, spslr_u64 *roffsets);

#endif
