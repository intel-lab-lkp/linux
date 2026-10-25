// SPDX-License-Identifier: GPL-2.0-only

#include <gcc-plugin.h>
#include <md5.h>

#include <cstdint>
#include <cstring>

#include "target_registry.h"
#include "layout_hash.h"

namespace
{

void append_u64(std::string &buf, std::uint64_t v)
{
	for (unsigned i = 0; i < 8; i++)
		buf.push_back(static_cast<char>((v >> (i * 8)) & 0xff));
}

void append_size(std::string &buf, std::size_t v)
{
	append_u64(buf, static_cast<std::uint64_t>(v));
}

void append_string(std::string &buf, const std::string &s)
{
	append_size(buf, s.size());
	buf.append(s);
}

std::string hash_hex(const unsigned char *data, std::size_t n)
{
	static constexpr char digits[] = "0123456789abcdef";

	std::string out;
	out.resize(n * 2);

	for (std::size_t i = 0; i < n; ++i) {
		out[i * 2] = digits[(data[i] >> 4) & 0x0f];
		out[i * 2 + 1] = digits[data[i] & 0x0f];
	}

	return out;
}

}

std::string
compute_layout_hash(const std::string &qname, std::size_t size,
		    const std::vector<target::physical_field> &fields)
{
	std::string buf;

	append_string(buf, "spslr-layout-hash-v2");

	append_string(buf, qname);
	append_size(buf, size);

	for (const target::physical_field &field : fields) {
		append_string(buf, field.name);
		append_size(buf, field.size);
		append_size(buf, field.offset);
		append_size(buf, field.alignment);
	}

	unsigned char digest[16];
	md5_buffer(buf.data(), buf.size(), digest);

	return hash_hex(digest, 16);
}
