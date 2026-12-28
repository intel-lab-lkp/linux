/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __QDA_ACCEL_H__
#define __QDA_ACCEL_H__

#include "drm.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define DRM_QDA_QUERY			0x00
#define DRM_QDA_GEM_CREATE		0x01
#define DRM_QDA_GEM_MMAP_OFFSET		0x02
#define DRM_QDA_REMOTE_INVOKE		0x03
#define DRM_QDA_REMOTE_SESSION_CREATE	0x04
#define DRM_QDA_REMOTE_MMAP		0x05
#define DRM_QDA_REMOTE_MUNMAP		0x06
#define DRM_QDA_REMOTE_SESSION_ATTACH	0x07
#define DRM_QDA_SET_OPTION		0x08

#define DRM_IOCTL_QDA_QUERY		DRM_IOWR(DRM_COMMAND_BASE + DRM_QDA_QUERY, \
					 struct drm_qda_query)
#define DRM_IOCTL_QDA_GEM_CREATE	DRM_IOWR(DRM_COMMAND_BASE + DRM_QDA_GEM_CREATE, \
					 struct drm_qda_gem_create)
#define DRM_IOCTL_QDA_GEM_MMAP_OFFSET	DRM_IOWR(DRM_COMMAND_BASE + DRM_QDA_GEM_MMAP_OFFSET, \
					 struct drm_qda_gem_mmap_offset)
#define DRM_IOCTL_QDA_REMOTE_INVOKE	DRM_IOWR(DRM_COMMAND_BASE + DRM_QDA_REMOTE_INVOKE, \
					 struct drm_qda_invoke_args)
#define DRM_IOCTL_QDA_REMOTE_SESSION_CREATE					\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_QDA_REMOTE_SESSION_CREATE,		\
		 struct drm_qda_init_create)
#define DRM_IOCTL_QDA_REMOTE_MMAP	DRM_IOWR(DRM_COMMAND_BASE + DRM_QDA_REMOTE_MMAP, \
					 struct drm_qda_mem_map)
#define DRM_IOCTL_QDA_REMOTE_MUNMAP	DRM_IOWR(DRM_COMMAND_BASE + DRM_QDA_REMOTE_MUNMAP, \
					 struct drm_qda_mem_unmap)
#define DRM_IOCTL_QDA_REMOTE_SESSION_ATTACH					\
	DRM_IOW(DRM_COMMAND_BASE + DRM_QDA_REMOTE_SESSION_ATTACH,		\
		struct drm_qda_remote_attach)
#define DRM_IOCTL_QDA_SET_OPTION	DRM_IOW(DRM_COMMAND_BASE + DRM_QDA_SET_OPTION, \
					 struct drm_qda_set_option)

/* Request types for drm_qda_mem_map.request */
#define QDA_REQUEST_MMAP	1	/* Map a whole buffer */
#define QDA_REQUEST_MEM_MAP	2	/* Map a region of a buffer, with attributes */

/* Query type definitions for drm_qda_query */
#define QDA_QUERY_DSP_NAME		1
#define QDA_QUERY_DSP_CAPABILITIES	2

/**
 * struct drm_qda_query - Device information query structure
 * @query_type: QDA_QUERY_* selector naming the property to query (input)
 * @payload: Per-query-type payload, selected by @query_type
 * @payload.dsp_name: Null-terminated name of the DSP domain behind this node,
 *                    one of the domain names the fastrpc devicetree binding
 *                    enumerates, for example "cdsp"
 *                    (output, QDA_QUERY_DSP_NAME)
 * @payload.cap: DSP capability attribute (QDA_QUERY_DSP_CAPABILITIES)
 * @payload.cap.attribute_id: Index of the attribute to read, as the DSP defines it
 *                    (input)
 * @payload.cap.capability: Value of that attribute (output)
 * @payload.reserved: Fixes the size of @payload; must be zero on input
 *
 * Used with DRM_IOCTL_QDA_QUERY to query a property of the device. One query
 * is made per call, and @query_type selects which member of @payload that
 * call uses:
 *
 * - QDA_QUERY_DSP_NAME: no input beyond @query_type, returns
 *   @payload.dsp_name.
 * - QDA_QUERY_DSP_CAPABILITIES: takes @payload.cap.attribute_id, returns
 *   @payload.cap.capability. Fails with -EOVERFLOW if the attribute is out of range,
 *   and with -EOPNOTSUPP if the DSP does not support capability queries.
 *
 * The whole of @payload must be zero on input for every query type defined so
 * far; a query type added later may take input in its own member, but never in
 * bytes another type has already defined. The driver rejects a non-zero value
 * where it expects zero with -EINVAL, and rejects an unknown @query_type the
 * same way, so that user space can tell an unsupported query on an older
 * kernel apart from one that returned nothing. @payload.reserved fixes the
 * size of the structure, so adding a query type does not change the ABI.
 */
struct drm_qda_query {
	__u32 query_type;
	union {
		__u8 dsp_name[16];
		struct {
			__u32 attribute_id;
			__u32 capability;
		} cap;
		__u8 reserved[28];
	} payload;
};

/**
 * struct drm_qda_gem_create - Buffer allocation parameters
 * @size: Size of the buffer to allocate in bytes (input)
 * @handle: Handle of the new buffer (output)
 * @pad: Must be zero
 *
 * Allocates a buffer the DSP can access and returns a handle to it. The
 * handle identifies the buffer in later ioctls, and the buffer is released
 * when the last handle to it is closed.
 */
struct drm_qda_gem_create {
	__u64 size;
	__u32 handle;
	__u32 pad;
};

/**
 * struct drm_qda_gem_mmap_offset - Buffer mmap offset query
 * @offset: Offset to pass to mmap() (output)
 * @handle: Handle of the buffer (input)
 * @pad: Must be zero
 *
 * Returns the offset at which a buffer can be mmap()ed on the accel node.
 */
struct drm_qda_gem_mmap_offset {
	__u64 offset;
	__u32 handle;
	__u32 pad;
};

/**
 * struct drm_qda_fastrpc_invoke_args - FastRPC invocation argument descriptor
 * @offset: Byte offset within the buffer at which the argument starts
 * @length: Length of the argument data in bytes
 * @handle: GEM handle of the buffer holding the argument
 * @attr: Argument attributes and flags
 *
 * Describes a single argument of a FastRPC invocation. Every argument lives
 * in a buffer, named by the handle it was created or imported under, and
 * @offset and @length must describe a region within that buffer. Userspace
 * imports any DMA-BUF fd to a GEM handle before passing it here; the driver
 * never accepts DMA-BUF fds directly.
 */
struct drm_qda_fastrpc_invoke_args {
	__u64 offset;
	__u64 length;
	__u32 handle;
	__u32 attr;
};

/**
 * struct drm_qda_invoke_args - Dynamic FastRPC invocation parameters
 * @handle: Remote handle to invoke on the DSP
 * @sc: Scalars value encoding the remote method and the argument counts
 * @args: User-space pointer to an array of struct
 *        drm_qda_fastrpc_invoke_args entries, one per argument @sc describes
 *
 * Runs a method on the DSP. Results are written directly into the argument
 * buffers, so there is nothing to read back from this structure.
 */
struct drm_qda_invoke_args {
	__u32 handle;
	__u32 sc;
	__u64 args;
};

/* Process attribute flags for drm_qda_init_create.attrs */
#define QDA_INIT_ATTR_UNSIGNED_MODULE	(1U << 3)

/*
 * Attributes an unprivileged caller may set. Any other bit, including one a
 * later kernel defines, requires CAP_SYS_ADMIN: the DSP acts on attributes
 * the kernel does not interpret, some of which select a more privileged
 * protection domain.
 */
#define QDA_INIT_ATTR_UNPRIVILEGED	QDA_INIT_ATTR_UNSIGNED_MODULE

/**
 * struct drm_qda_init_create - DSP process creation parameters
 * @filelen: Length of the ELF image in bytes
 * @filehandle: Handle of the buffer holding the ELF image
 * @attrs: Process attribute flags
 * @siglen: Length of the signature data in bytes
 * @file: Reserved, must be zero
 *
 * Creates a process on the DSP for this file to run in. The kernel does not
 * parse, relocate or execute the image: it hands the buffer named by
 * @filehandle to the DSP, which enforces its own signing policy.
 *
 * @attrs is passed to the DSP, which acts on bits the kernel does not
 * interpret. Only QDA_INIT_ATTR_UNSIGNED_MODULE may be set without
 * CAP_SYS_ADMIN, and setting it creates an unsigned process; any other bit,
 * and a signed process, requires CAP_SYS_ADMIN. Unknown bits are rejected
 * with -EINVAL rather than forwarded, so a bit a later kernel gives a meaning
 * to cannot be set by a caller that predates it.
 *
 * Creating a process again on the same file replaces the first. The memory
 * the DSP loaded the image into is the process heap, so it is held for as
 * long as the process exists and is released when the file is closed.
 */
struct drm_qda_init_create {
	__u32 filelen;
	__u32 filehandle;
	__u32 attrs;
	__u32 siglen;
	__u64 file;
};

/**
 * struct drm_qda_mem_map - Parameters for mapping a buffer into the DSP
 * @request: QDA_REQUEST_MMAP or QDA_REQUEST_MEM_MAP
 * @flags: Mapping flags for the DSP (cache attributes, permissions)
 * @handle: Handle of the buffer to map
 * @attrs: Mapping attributes (QDA_REQUEST_MEM_MAP)
 * @dsp_handle: Identifier the DSP tracks the buffer by (QDA_REQUEST_MEM_MAP)
 * @map_handle: Handle naming this mapping, for the unmap ioctl (output)
 * @offset: Offset within the buffer (QDA_REQUEST_MEM_MAP)
 * @vaddrin: Address the DSP should map the buffer at, if it can (input)
 * @size: Length of the region to map in bytes, or 0 for the whole buffer
 * @vaddrout: Address the DSP mapped the buffer at (output)
 *
 * Makes a buffer visible to the DSP of this file ahead of the calls that use
 * it. QDA_REQUEST_MMAP maps a whole buffer and uses @handle, @flags,
 * @vaddrin, @size and @vaddrout. QDA_REQUEST_MEM_MAP maps a region of it with
 * caller-chosen attributes and uses every field.
 *
 * A mapping is an object in its own right, named by @map_handle, which is
 * what DRM_IOCTL_QDA_REMOTE_MUNMAP takes: the driver already knows the
 * address and length it mapped, so it does not have to trust a caller to
 * describe them again. The mapping holds a reference on the buffer it maps,
 * so the GEM handle may be closed while the mapping exists; the memory is
 * released once the mapping is removed, at the latest when the file is
 * closed.
 */
struct drm_qda_mem_map {
	__u32 request;
	__u32 flags;
	__u32 handle;
	__u32 attrs;
	__s32 dsp_handle;
	__u32 map_handle;
	__u64 offset;
	__u64 vaddrin;
	__u64 size;
	__u64 vaddrout;
};

/**
 * struct drm_qda_mem_unmap - Parameters for removing a DSP mapping
 * @map_handle: Handle DRM_IOCTL_QDA_REMOTE_MMAP returned for the mapping
 * @pad: Must be zero
 *
 * Removes a mapping made with DRM_IOCTL_QDA_REMOTE_MMAP. The mapping is named
 * by the handle that call returned, not by the address and length it was made
 * with: the driver recorded those itself, so it does not have to trust a
 * caller to describe a mapping it already knows about, and the request type
 * does not have to be repeated either.
 *
 * The buffer the mapping holds is released once the DSP has dropped the
 * mapping, so closing the GEM handle first is allowed. Mappings still present
 * when the file is closed are dropped by the DSP when it releases the
 * session's process, and their buffers are released after that.
 */
struct drm_qda_mem_unmap {
	__u32 map_handle;
	__u32 pad;
};

/* Protection domains for drm_qda_remote_attach.pd_type */
#define QDA_ATTACH_ROOT_PD	1
#define QDA_ATTACH_SENSORS_PD	2
#define QDA_ATTACH_AUDIO_PD	3

/**
 * struct drm_qda_remote_attach - Parameters for attaching to a DSP protection domain
 * @pd_type: QDA_ATTACH_ROOT_PD, QDA_ATTACH_SENSORS_PD or QDA_ATTACH_AUDIO_PD
 * @namelen: Length of @name including the NUL, or 0 if the domain is unnamed
 * @name: Name of the domain to attach to (QDA_ATTACH_AUDIO_PD)
 *
 * Binds this file to a protection domain that already exists on the DSP,
 * instead of creating one with DRM_IOCTL_QDA_REMOTE_SESSION_CREATE. Every
 * later request on the file is directed at it. Fails with EBUSY if a process
 * has already been created on the file.
 *
 * Root and Sensors domains are unnamed, so @namelen must be 0 and @name must
 * be all zero for those. @name is only read when the domain being attached to
 * is named, which the driver rejects with -EINVAL otherwise, so that a field
 * a later kernel gives a meaning to cannot already carry a value an older
 * caller left in it.
 *
 * Requires CAP_SYS_ADMIN.
 */
struct drm_qda_remote_attach {
	__u32 pd_type;
	__u32 namelen;
	__u8 name[64];
};

/* Option selectors for drm_qda_set_option.request_id */
#define QDA_SET_OPTION_POLL_MODE	1

/* Values for drm_qda_set_option.payload.value with QDA_SET_OPTION_POLL_MODE */
#define QDA_POLL_MODE_DISABLE	0
#define QDA_POLL_MODE_ENABLE	1

/**
 * struct drm_qda_set_option - Set a per-file option
 * @request_id: QDA_SET_OPTION_* selector naming the option to set (input)
 * @payload: Per-option payload, selected by @request_id
 * @payload.value: Value of the option (input, QDA_SET_OPTION_POLL_MODE)
 * @payload.reserved: Fixes the size of @payload; must be zero on input
 *
 * Used with DRM_IOCTL_QDA_SET_OPTION to change how the driver handles later
 * requests on this file. One option is set per call, and @request_id selects
 * which member of @payload that call uses:
 *
 * - QDA_SET_OPTION_POLL_MODE: takes @payload.value, QDA_POLL_MODE_ENABLE or
 *   QDA_POLL_MODE_DISABLE. While enabled, the driver polls shared memory for
 *   completion of invocations of a dynamically loaded module in a user PD,
 *   instead of waiting for the interrupt-based response, trading CPU cycles
 *   for lower round-trip latency. If the DSP has not answered within the
 *   polling window, the driver falls back to waiting for the response. Fails
 *   with -EOPNOTSUPP on a DSP whose firmware does not support it.
 *
 * The bytes of @payload that the selected option does not define must be zero,
 * so that a field given a meaning later cannot already carry a value an older
 * caller left in it; an option added later may take input in its own member,
 * but never in bytes another option has already defined. The driver rejects a
 * non-zero value where it expects zero with -EINVAL, and rejects an unknown
 * @request_id the same way, so that user space can tell an unsupported option
 * on an older kernel apart from one that took effect. @payload.reserved fixes
 * the size of the structure, so adding an option does not change the ABI.
 */
struct drm_qda_set_option {
	__u32 request_id;
	union {
		__u32 value;
		__u8 reserved[28];
	} payload;
};

#if defined(__cplusplus)
}
#endif

#endif /* __QDA_ACCEL_H__ */
