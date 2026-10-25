/* SPDX-License-Identifier: GPL-2.0 */

#ifndef PINPOINT_LAYOUT_HASH_H
#define PINPOINT_LAYOUT_HASH_H

#include <array>
#include <vector>
#include <string>
#include <cstddef>

std::string
compute_layout_hash(const std::string &qname, std::size_t size,
		    const std::vector<target::physical_field> &fields);

#endif
