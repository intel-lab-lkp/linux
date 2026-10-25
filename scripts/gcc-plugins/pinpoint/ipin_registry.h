/* SPDX-License-Identifier: GPL-2.0 */

#ifndef PINPOINT_IPIN_REGISTRY_H
#define PINPOINT_IPIN_REGISTRY_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <limits>
#include <map>

struct ipin {
	enum class state { pin, live };

	enum class kind { s8, u8, s16, u16, s32, u32, s64, u64 };

	state status = state::pin;

	/* The function that calculates the pins value at runtime and
	   the initial pin value.  */
	tree calculator = NULL_TREE;
	std::uint64_t initial = 0;
	kind patch_kind = kind::u64;

	/*
	 * The field-address symbol are available once the pin is marked
	 * live and its final inline assembly has been constructed.
	 */
	std::string symbol;

	using handle = std::size_t;
	static constexpr handle invalid = std::numeric_limits<handle>::max();

	/* Register new ipin to track through compilation */
	static handle make_deferred(tree calculator, std::uint64_t initial,
				    kind patch_kind);

	/* Construct a GIMPLE ipin - currently as ASM statement */
	static gimple *make_gimple_pin(tree lhs, handle pin);

	/* Check if an RTL instruction is an ipin */
	static handle identify_rtl_pin(rtx x);

	/* Mark an ipin as being present in the final asm */
	static void mark_live(handle pin, rtx at);
	static std::size_t live_count();

	static std::size_t kind_size_bytes(kind patch_kind);

	/* Inspect the state of one or more ipins */
	static const std::map<handle, ipin> &inspect();
	static const ipin *inspect(handle pin);

	/* Reset ipin registry */
	static void reset();
};

#endif
