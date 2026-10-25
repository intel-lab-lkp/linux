// SPDX-License-Identifier: GPL-2.0-only

#include "spslr_randomizer.h"

#include "spslr_env.h"
#include "pinpoint.h"

#define SPSLR_RANDOMIZER_RETRIES 64

static spslr_u64 __init align_up(spslr_u64 value, spslr_u64 alignment)
{
	if (alignment <= 1)
		return value;

	spslr_u64 remainder = value % alignment;
	if (remainder == 0)
		return value;

	return value + alignment - remainder;
}

/*
 * Return a random integer in [0, BOUND).
 *
 * Modulo bias is negligible for the field counts used here.
 */
static spslr_u64 __init random_bounded(spslr_u64 bound)
{
	return !bound ? 0 : spslr_env_random_u64() % bound;
}

static void __init initialize_permutation(spslr_u64 *order, spslr_u64 count)
{
	for (spslr_u64 i = 0; i < count; ++i)
		order[i] = i;
}

static void __init fisher_yates(spslr_u64 *order, spslr_u64 count)
{
	if (count < 2)
		return;

	for (spslr_u64 i = count - 1; i > 0; --i) {
		spslr_u64 j = random_bounded(i + 1);

		spslr_u64 tmp = order[i];
		order[i] = order[j];
		order[j] = tmp;
	}
}

/*
 * Move order[from] to order[to], where to < from, while preserving the
 * relative order of every intervening element.
 */
static void __init pull_forward(spslr_u64 *order, spslr_u64 to, spslr_u64 from)
{
	spslr_u64 selected = order[from];

	for (spslr_u64 i = from; i > to; --i)
		order[i] = order[i - 1];

	order[to] = selected;
}

static const struct spslr_target_field *__init
field_at_order_position(const struct spslr_target_layout *layout,
			const spslr_u64 *order, spslr_u64 i)
{
	if (!layout || !order || i >= layout->field_cnt)
		return NULL;

	spslr_u64 original_index = order[i];

	if (original_index >= layout->field_cnt)
		return NULL;

	return &layout->fields[original_index];
}

/*
 * Greedily rearrange ORDER to fill alignment holes.
 *
 * ORDER maps:
 *
 *     final position -> original field index
 *
 * On success, RESULT_SIZE contains the occupied size before tail padding.
 */
static int __init collapse_layout(const struct spslr_target_layout *layout,
				  spslr_u64 *order, spslr_u64 *result_size)
{
	if (!layout || !order || !result_size)
		return -1;

	spslr_u64 position = 0;
	spslr_u64 i = 0;

	while (i < layout->field_cnt) {
		const struct spslr_target_field *anchor =
			field_at_order_position(layout, order, i);

		if (!anchor || anchor->alignment == 0)
			return -1;

		spslr_u64 anchor_start = align_up(position, anchor->alignment);

		if (anchor_start != position) {
			spslr_u64 candidate = i + 1;

			for (; candidate < layout->field_cnt; ++candidate) {
				const struct spslr_target_field *candidate_field =
					field_at_order_position(layout, order,
								candidate);

				if (!candidate_field ||
				    candidate_field->alignment == 0)
					return -1;

				spslr_u64 candidate_start = align_up(
					position, candidate_field->alignment);

				if (candidate_start < position)
					return -1;

				/*
				 * Candidate must fit entirely into the hole before
				 * the current anchor.
				 */
				if (candidate_start <= anchor_start &&
				    candidate_field->size <=
					    anchor_start - candidate_start) {
					break;
				}
			}

			if (candidate < layout->field_cnt) {
				pull_forward(order, i, candidate);

				const struct spslr_target_field *selected =
					field_at_order_position(layout, order,
								i);

				spslr_u64 start =
					align_up(position, selected->alignment);

				position = start + selected->size;
				++i;
				continue;
			}
		}

		position = anchor_start + anchor->size;
		++i;
	}

	*result_size = position;
	return 0;
}

/*
 * Publish:
 *
 *     roffsets[original_field_index]
 *         = randomized byte offset
 */
static int __init publish_offsets(const struct spslr_target_layout *layout,
				  const spslr_u64 *order, spslr_u64 *roffsets)
{
	if (!layout || !order || !roffsets)
		return -1;

	spslr_u64 position = 0;

	for (spslr_u64 i = 0; i < layout->field_cnt; ++i) {
		spslr_u64 original_index = order[i];

		if (original_index >= layout->field_cnt)
			return -1;

		const struct spslr_target_field *field =
			&layout->fields[original_index];

		spslr_u64 start = align_up(position, field->alignment);

		if (start > layout->size)
			return -1;

		if (field->size > layout->size - start)
			return -1;

		roffsets[original_index] = start;
		position = start + field->size;
	}

	return 0;
}

/*
 * Restore the compile-time layout after an unexpected publication failure.
 */
static void __init restore_initial_offsets(
	const struct spslr_target_layout *layout, spslr_u64 *roffsets)
{
	if (!layout || !roffsets)
		return;

	for (spslr_u64 i = 0; i < layout->field_cnt; ++i)
		roffsets[i] = layout->fields[i].offset;
}

int __init spslr_randomize(const struct spslr_target *target,
			   spslr_u64 *roffsets)
{
	if (!target || !target->layout)
		return -1;

	const struct spslr_target_layout *layout = target->layout;

	if (layout->field_cnt == 0)
		return 0;

	if (!layout->fields || !roffsets)
		return -1;

	restore_initial_offsets(layout, roffsets);

	spslr_u64 order_size = layout->field_cnt * sizeof(spslr_u64);
	spslr_u64 *order = (spslr_u64 *)spslr_env_early_malloc(order_size);

	if (!order)
		return -1;

	int result = -1;

	for (spslr_u64 attempt = 0; attempt < SPSLR_RANDOMIZER_RETRIES;
	     ++attempt) {
		initialize_permutation(order, layout->field_cnt);

		fisher_yates(order, layout->field_cnt);

		spslr_u64 used_size;

		if (collapse_layout(layout, order, &used_size) < 0)
			goto finish;

		/* Retry if layout is too large. Should very rarely happen
		   after collapse. */
		if (used_size > layout->size)
			continue;

		if (publish_offsets(layout, order, roffsets) < 0) {
			restore_initial_offsets(layout, roffsets);
			goto finish;
		}

		result = 0;
		goto finish;
	}

finish:
	spslr_env_early_free(order, order_size);
	return result;
}
