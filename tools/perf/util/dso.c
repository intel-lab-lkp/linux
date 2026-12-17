// SPDX-License-Identifier: GPL-2.0
#include "dso.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>

#include <asm/bug.h>
#include <fcntl.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/zalloc.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include "annotate-data.h"
#include "auxtrace.h"
#include "compress.h"
#include "debug.h"
#include "dsos.h"
#include "env.h"
#include "libbfd.h"
#include "libdw.h"
#include "machine.h"
#include "map.h"
#include "namespaces.h"
#include "path.h"
#include "srcline.h"
#include "string2.h"
#include "symbol.h"
#include "util.h" /* O_CLOEXEC for older systems */
#include "vdso.h"

#ifdef HAVE_LIBBPF_SUPPORT
#include <bpf/libbpf.h>

#include "bpf-event.h"
#include "bpf-utils.h"
#endif

static const char * const debuglink_paths[] = {
	"%.0s%s",
	"%s/%s",
	"%s/.debug/%s",
	"/usr/lib/debug%s/%s"
};

void dso__set_nsinfo(struct dso *dso, struct nsinfo *nsi)
{
	nsinfo__put(RC_CHK_ACCESS(dso)->nsinfo);
	RC_CHK_ACCESS(dso)->nsinfo = nsi;
}

char dso__symtab_origin(const struct dso *dso)
{
	static const char origin[] = {
		[DSO_BINARY_TYPE__KALLSYMS]			= 'k',
		[DSO_BINARY_TYPE__VMLINUX]			= 'v',
		[DSO_BINARY_TYPE__JAVA_JIT]			= 'j',
		[DSO_BINARY_TYPE__DEBUGLINK]			= 'l',
		[DSO_BINARY_TYPE__BUILD_ID_CACHE]		= 'B',
		[DSO_BINARY_TYPE__BUILD_ID_CACHE_DEBUGINFO]	= 'D',
		[DSO_BINARY_TYPE__FEDORA_DEBUGINFO]		= 'f',
		[DSO_BINARY_TYPE__UBUNTU_DEBUGINFO]		= 'u',
		[DSO_BINARY_TYPE__MIXEDUP_UBUNTU_DEBUGINFO]	= 'x',
		[DSO_BINARY_TYPE__OPENEMBEDDED_DEBUGINFO]	= 'o',
		[DSO_BINARY_TYPE__BUILDID_DEBUGINFO]		= 'b',
		[DSO_BINARY_TYPE__SYSTEM_PATH_DSO]		= 'd',
		[DSO_BINARY_TYPE__SYSTEM_PATH_KMODULE]		= 'K',
		[DSO_BINARY_TYPE__SYSTEM_PATH_KMODULE_COMP]	= 'm',
		[DSO_BINARY_TYPE__GUEST_KALLSYMS]		= 'g',
		[DSO_BINARY_TYPE__GUEST_KMODULE]		= 'G',
		[DSO_BINARY_TYPE__GUEST_KMODULE_COMP]		= 'M',
		[DSO_BINARY_TYPE__GUEST_VMLINUX]		= 'V',
		[DSO_BINARY_TYPE__GNU_DEBUGDATA]		= 'n',
	};

	if (dso == NULL || dso__symtab_type(dso) == DSO_BINARY_TYPE__NOT_FOUND)
		return '!';
	return origin[dso__symtab_type(dso)];
}

bool dso__is_object_file(const struct dso *dso)
{
	switch (dso__binary_type(dso)) {
	case DSO_BINARY_TYPE__KALLSYMS:
	case DSO_BINARY_TYPE__GUEST_KALLSYMS:
	case DSO_BINARY_TYPE__JAVA_JIT:
	case DSO_BINARY_TYPE__BPF_PROG_INFO:
	case DSO_BINARY_TYPE__BPF_IMAGE:
	case DSO_BINARY_TYPE__OOL:
		return false;
	case DSO_BINARY_TYPE__VMLINUX:
	case DSO_BINARY_TYPE__GUEST_VMLINUX:
	case DSO_BINARY_TYPE__DEBUGLINK:
	case DSO_BINARY_TYPE__BUILD_ID_CACHE:
	case DSO_BINARY_TYPE__BUILD_ID_CACHE_DEBUGINFO:
	case DSO_BINARY_TYPE__FEDORA_DEBUGINFO:
	case DSO_BINARY_TYPE__UBUNTU_DEBUGINFO:
	case DSO_BINARY_TYPE__MIXEDUP_UBUNTU_DEBUGINFO:
	case DSO_BINARY_TYPE__BUILDID_DEBUGINFO:
	case DSO_BINARY_TYPE__GNU_DEBUGDATA:
	case DSO_BINARY_TYPE__SYSTEM_PATH_DSO:
	case DSO_BINARY_TYPE__GUEST_KMODULE:
	case DSO_BINARY_TYPE__GUEST_KMODULE_COMP:
	case DSO_BINARY_TYPE__SYSTEM_PATH_KMODULE:
	case DSO_BINARY_TYPE__SYSTEM_PATH_KMODULE_COMP:
	case DSO_BINARY_TYPE__KCORE:
	case DSO_BINARY_TYPE__GUEST_KCORE:
	case DSO_BINARY_TYPE__OPENEMBEDDED_DEBUGINFO:
	case DSO_BINARY_TYPE__NOT_FOUND:
	default:
		return true;
	}
}

int dso__read_binary_type_filename(const struct dso *dso,
				   enum dso_binary_type type,
				   const char *root_dir, char *filename, size_t size)
{
	char build_id_hex[SBUILD_ID_SIZE];
	char relative[PATH_MAX];
	int ret = 0;
	size_t len;

	switch (type) {
	case DSO_BINARY_TYPE__DEBUGLINK:
	{
		const char *last_slash;
		char dso_dir[PATH_MAX];
		char symfile[PATH_MAX];
		unsigned int i;

		len = __symbol__join_symfs(filename, size, dso__long_name(dso));
		last_slash = filename + len;
		while (last_slash != filename && *last_slash != '/')
			last_slash--;

		strncpy(dso_dir, filename, last_slash - filename);
		dso_dir[last_slash-filename] = '\0';

		if (!is_regular_file(filename)) {
			ret = -1;
			break;
		}

		ret = filename__read_debuglink(filename, symfile, PATH_MAX);
		if (ret)
			break;

		/* Check predefined locations where debug file might reside */
		ret = -1;
		for (i = 0; i < ARRAY_SIZE(debuglink_paths); i++) {
			snprintf(filename, size,
					debuglink_paths[i], dso_dir, symfile);
			if (is_regular_file(filename)) {
				ret = 0;
				break;
			}
		}

		break;
	}
	case DSO_BINARY_TYPE__BUILD_ID_CACHE:
		if (__dso__build_id_filename(dso, filename, size, false,
					     /*is_kallsyms=*/false) == NULL)
			ret = -1;
		break;

	case DSO_BINARY_TYPE__BUILD_ID_CACHE_DEBUGINFO:
		if (__dso__build_id_filename(dso, filename, size, true,
					     /*is_kallsyms=*/false) == NULL)
			ret = -1;
		break;

	case DSO_BINARY_TYPE__FEDORA_DEBUGINFO:
		snprintf(relative, sizeof(relative), "/usr/lib/debug%s.debug",
			 dso__long_name(dso));
		__symbol__join_symfs(filename, size, relative);
		break;

	case DSO_BINARY_TYPE__UBUNTU_DEBUGINFO:
		snprintf(relative, sizeof(relative), "/usr/lib/debug%s",
			 dso__long_name(dso));
		__symbol__join_symfs(filename, size, relative);
		break;

	case DSO_BINARY_TYPE__MIXEDUP_UBUNTU_DEBUGINFO:
		/*
		 * Ubuntu can mixup /usr/lib with /lib, putting debuginfo in
		 * /usr/lib/debug/lib when it is expected to be in
		 * /usr/lib/debug/usr/lib
		 */
		if (strlen(dso__long_name(dso)) < 9 ||
		    strncmp(dso__long_name(dso), "/usr/lib/", 9)) {
			ret = -1;
			break;
		}
		snprintf(relative, sizeof(relative), "/usr/lib/debug%s",
			 dso__long_name(dso) + 4);
		__symbol__join_symfs(filename, size, relative);
		break;

	case DSO_BINARY_TYPE__OPENEMBEDDED_DEBUGINFO:
	{
		const char *last_slash;
		size_t dir_size;

		last_slash = dso__long_name(dso) + dso__long_name_len(dso);
		while (last_slash != dso__long_name(dso) && *last_slash != '/')
			last_slash--;

		dir_size = last_slash - dso__long_name(dso) + 2;
		if (dir_size > sizeof(relative)) {
			ret = -1;
			break;
		}
		len = scnprintf(relative, dir_size, "%s", dso__long_name(dso));
		scnprintf(relative + len, sizeof(relative) - len, ".debug%s",
			  last_slash);
		__symbol__join_symfs(filename, size, relative);
		break;
	}

	case DSO_BINARY_TYPE__BUILDID_DEBUGINFO:
		if (!dso__has_build_id(dso)) {
			ret = -1;
			break;
		}

		build_id__snprintf(dso__bid(dso), build_id_hex, sizeof(build_id_hex));
		/*
		 * The build id cache layout splits the first two characters off
		 * into a directory name, so the basename of the hierarchy path
		 * is only part of the build id. Name the flat file after the
		 * whole build id instead.
		 */
		if (symbol_conf.symfs_layout_flat)
			snprintf(relative, sizeof(relative), "/%s.debug",
				 build_id_hex);
		else
			snprintf(relative, sizeof(relative),
				 "/usr/lib/debug/.build-id/%.2s/%s.debug",
				 build_id_hex, build_id_hex + 2);
		__symbol__join_symfs(filename, size, relative);
		break;

	case DSO_BINARY_TYPE__VMLINUX:
	case DSO_BINARY_TYPE__GUEST_VMLINUX:
	case DSO_BINARY_TYPE__SYSTEM_PATH_DSO:
	case DSO_BINARY_TYPE__GNU_DEBUGDATA:
		__symbol__join_symfs(filename, size, dso__long_name(dso));
		break;

	case DSO_BINARY_TYPE__GUEST_KMODULE:
	case DSO_BINARY_TYPE__GUEST_KMODULE_COMP:
		path__join3(filename, size, symbol_conf.symfs,
			    root_dir, dso__long_name(dso));
		break;

	case DSO_BINARY_TYPE__SYSTEM_PATH_KMODULE:
	case DSO_BINARY_TYPE__SYSTEM_PATH_KMODULE_COMP:
		__symbol__join_symfs(filename, size, dso__long_name(dso));
		break;

	case DSO_BINARY_TYPE__KCORE:
	case DSO_BINARY_TYPE__GUEST_KCORE:
		snprintf(filename, size, "%s", dso__long_name(dso));
		break;

	default:
	case DSO_BINARY_TYPE__KALLSYMS:
	case DSO_BINARY_TYPE__GUEST_KALLSYMS:
	case DSO_BINARY_TYPE__JAVA_JIT:
	case DSO_BINARY_TYPE__BPF_PROG_INFO:
	case DSO_BINARY_TYPE__BPF_IMAGE:
	case DSO_BINARY_TYPE__OOL:
	case DSO_BINARY_TYPE__NOT_FOUND:
		ret = -1;
		break;
	}

	return ret;
}

enum {
	COMP_ID__NONE = 0,
};

static const struct {
	const char *fmt;
	int (*decompress)(const char *input, int output);
	bool (*is_compressed)(const char *input);
} compressions[] = {
	[COMP_ID__NONE] = { .fmt = NULL, },
#ifdef HAVE_ZLIB_SUPPORT
	{ "gz", gzip_decompress_to_file, gzip_is_compressed },
#endif
#ifdef HAVE_LZMA_SUPPORT
	{ "xz", lzma_decompress_to_file, lzma_is_compressed },
#endif
	{ NULL, NULL, NULL },
};

static int is_supported_compression(const char *ext)
{
	unsigned i;

	for (i = 1; compressions[i].fmt; i++) {
		if (!strcmp(ext, compressions[i].fmt))
			return i;
	}
	return COMP_ID__NONE;
}

bool is_kernel_module(const char *pathname, int cpumode)
{
	struct kmod_path m;
	int mode = cpumode & PERF_RECORD_MISC_CPUMODE_MASK;

	WARN_ONCE(mode != cpumode,
		  "Internal error: passing unmasked cpumode (%x) to is_kernel_module",
		  cpumode);

	switch (mode) {
	case PERF_RECORD_MISC_USER:
	case PERF_RECORD_MISC_HYPERVISOR:
	case PERF_RECORD_MISC_GUEST_USER:
		return false;
	/* Treat PERF_RECORD_MISC_CPUMODE_UNKNOWN as kernel */
	default:
		if (kmod_path__parse(&m, pathname)) {
			pr_err("Failed to check whether %s is a kernel module or not. Assume it is.",
					pathname);
			return true;
		}
	}

	return m.kmod;
}

bool dso__needs_decompress(struct dso *dso)
{
	return dso__symtab_type(dso) == DSO_BINARY_TYPE__SYSTEM_PATH_KMODULE_COMP ||
		dso__symtab_type(dso) == DSO_BINARY_TYPE__GUEST_KMODULE_COMP;
}

int filename__decompress(const char *name, char *pathname,
			 size_t len, int comp, int *err)
{
	char tmpbuf[] = KMOD_DECOMP_NAME;
	int fd = -1;

	/*
	 * We have proper compression id for DSO and yet the file
	 * behind the 'name' can still be plain uncompressed object.
	 *
	 * The reason is behind the logic we open the DSO object files,
	 * when we try all possible 'debug' objects until we find the
	 * data. So even if the DSO is represented by 'krava.xz' module,
	 * we can end up here opening ~/.debug/....23432432/debug' file
	 * which is not compressed.
	 *
	 * To keep this transparent, we detect this and return the file
	 * descriptor to the uncompressed file.
	 */
	if (!compressions[comp].is_compressed(name)) {
		fd = open(name, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			*err = errno;
		if (pathname && len > 0)
			pathname[0] = '\0';
		return fd;
	}

	fd = mkostemp(tmpbuf, O_CLOEXEC);
	if (fd < 0) {
		*err = errno;
		return -1;
	}

	if (compressions[comp].decompress(name, fd)) {
		*err = DSO_LOAD_ERRNO__DECOMPRESSION_FAILURE;
		close(fd);
		fd = -1;
	}

	if (!pathname || (fd < 0))
		unlink(tmpbuf);

	if (pathname && (fd >= 0))
		strlcpy(pathname, tmpbuf, len);

	return fd;
}

static int decompress_kmodule(struct dso *dso, const char *name,
			      char *pathname, size_t len)
{
	if (!dso__needs_decompress(dso))
		return -1;

	if (dso__comp(dso) == COMP_ID__NONE)
		return -1;

	return filename__decompress(name, pathname, len, dso__comp(dso), dso__load_errno(dso));
}

int dso__decompress_kmodule_fd(struct dso *dso, const char *name)
{
	return decompress_kmodule(dso, name, NULL, 0);
}

int dso__decompress_kmodule_path(struct dso *dso, const char *name,
				 char *pathname, size_t len)
{
	int fd = decompress_kmodule(dso, name, pathname, len);

	/* decompress_kmodule() returns -1 on failure, don't close(-1) */
	if (fd >= 0)
		close(fd);
	return fd >= 0 ? 0 : -1;
}

/*
 * Parses kernel module specified in @path and updates
 * @m argument like:
 *
 *    @comp - true if @path contains supported compression suffix,
 *            false otherwise
 *    @kmod - true if @path contains '.ko' suffix in right position,
 *            false otherwise
 *    @name - if (@alloc_name && @kmod) is true, it contains strdup-ed base name
 *            of the kernel module without suffixes, otherwise strudup-ed
 *            base name of @path
 *    @ext  - if (@alloc_ext && @comp) is true, it contains strdup-ed string
 *            the compression suffix
 *
 * Returns 0 if there's no strdup error, -ENOMEM otherwise.
 */
int __kmod_path__parse(struct kmod_path *m, const char *path,
		       bool alloc_name)
{
	const char *name = strrchr(path, '/');
	const char *ext  = strrchr(path, '.');
	bool is_simple_name = false;

	memset(m, 0x0, sizeof(*m));
	name = name ? name + 1 : path;

	/*
	 * '.' is also a valid character for module name. For example:
	 * [aaa.bbb] is a valid module name. '[' should have higher
	 * priority than '.ko' suffix.
	 *
	 * The kernel names are from machine__mmap_name. Such
	 * name should belong to kernel itself, not kernel module.
	 */
	if (name[0] == '[') {
		is_simple_name = true;
		if ((strncmp(name, "[kernel.kallsyms]", 17) == 0) ||
		    (strncmp(name, "[guest.kernel.kallsyms", 22) == 0) ||
		    (strncmp(name, "[vdso]", 6) == 0) ||
		    (strncmp(name, "[vdso32]", 8) == 0) ||
		    (strncmp(name, "[vdsox32]", 9) == 0) ||
		    (strncmp(name, "[vsyscall]", 10) == 0)) {
			m->kmod = false;

		} else
			m->kmod = true;
	}

	/* No extension, just return name. */
	if ((ext == NULL) || is_simple_name) {
		if (alloc_name) {
			m->name = strdup(name);
			return m->name ? 0 : -ENOMEM;
		}
		return 0;
	}

	m->comp = is_supported_compression(ext + 1);
	if (m->comp > COMP_ID__NONE)
		ext -= 3;

	/* Check .ko extension only if there's enough name left. */
	if (ext > name)
		m->kmod = !strncmp(ext, ".ko", 3);

	if (alloc_name) {
		if (m->kmod) {
			if (asprintf(&m->name, "[%.*s]", (int) (ext - name), name) == -1)
				return -ENOMEM;
		} else {
			if (asprintf(&m->name, "%s", name) == -1)
				return -ENOMEM;
		}

		strreplace(m->name, '-', '_');
	}

	return 0;
}

void dso__set_module_info(struct dso *dso, struct kmod_path *m,
			  struct machine *machine)
{
	if (machine__is_host(machine))
		dso__set_symtab_type(dso, DSO_BINARY_TYPE__SYSTEM_PATH_KMODULE);
	else
		dso__set_symtab_type(dso, DSO_BINARY_TYPE__GUEST_KMODULE);

	/* _KMODULE_COMP should be next to _KMODULE */
	if (m->kmod && m->comp) {
		dso__set_symtab_type(dso, dso__symtab_type(dso) + 1);
		dso__set_comp(dso, m->comp);
	}

	dso__set_is_kmod(dso);
	dso__set_short_name(dso, strdup(m->name), true);
}

#define DSO_DATA_EMFILE_MAX_RETRIES	3

/**
 * struct dso_data_entry - Per-binary-type file descriptor and data cache state
 * @node: List node linking this entry into &struct dso_data.entries
 * @cache: RB-tree root of cached data blocks (&struct dso_cache) for @type
 * @type: Binary type of the backing file (e.g., executable, debuginfo, symtab)
 * @fd: Open file descriptor for @type, or -1 if closed
 * @emfile_retries: Consecutive -EMFILE open retry count for @type
 * @file_size: Cached size in bytes of the backing file for @type, or 0 if unset
 *
 * Protected by &struct dso_data.lock.
 */
struct dso_data_entry {
	struct list_head	node;
	struct rb_root		cache;
	enum dso_binary_type	type;
	int			fd;
	u8			emfile_retries;
	u64			file_size;
};

/*
 * Global list of open DSOs and the counter.
 */
DEFINE_MUTEX(dso__data_open_lock);
static struct list_head dso__data_open __guarded_by(&dso__data_open_lock) =
	LIST_HEAD_INIT(dso__data_open);
static long dso__data_open_cnt __guarded_by(&dso__data_open_lock);

static void dso__list_add(struct dso *dso) __must_hold(&dso__data_open_lock)
{
	struct dso_data *dso_data = dso__data(dso);

	if (list_empty(&dso_data->open_entry)) {
		/* Assume the dso is part of dsos, holding it live while on dso__data_open. */
		assert(dso__dsos(dso));
		list_add_tail(&dso_data->open_entry, &dso__data_open);
	} else {
		list_move_tail(&dso_data->open_entry, &dso__data_open);
	}
	dso__data_open_cnt++;
}

static struct dso_data_entry *
dso_data__find_entry(struct dso *dso, enum dso_binary_type type)
{
	struct dso_data_entry *entry;

	list_for_each_entry(entry, &dso__data(dso)->entries, node) {
		if (entry->type == type)
			return entry;
	}
	return NULL;
}

static struct dso_data_entry *
dso_data__get_entry(struct dso *dso, enum dso_binary_type type)
{
	struct dso_data_entry *entry, *existing;

	down_read(&dso__data(dso)->lock);
	entry = dso_data__find_entry(dso, type);
	up_read(&dso__data(dso)->lock);
	if (entry)
		return entry;

	entry = zalloc(sizeof(*entry));
	if (!entry)
		return NULL;

	down_write(&dso__data(dso)->lock);
	existing = dso_data__find_entry(dso, type);
	if (existing) {
		up_write(&dso__data(dso)->lock);
		free(entry);
		return existing;
	}

	entry->cache = RB_ROOT;
	entry->type = type;
	entry->fd = -1;
	list_add_tail(&entry->node, &dso__data(dso)->entries);
	up_write(&dso__data(dso)->lock);

	return entry;
}

static void close_first_dso(void);

static int do_open_once(char *name)
{
	int fd = open(name, O_RDONLY|O_CLOEXEC);
	int err;

	if (fd >= 0)
		return fd;

	err = errno;
	pr_debug("dso open failed: %m\n");
	return err ? -err : -EINVAL;
}

char *dso__filename_with_chroot(const struct dso *dso, const char *filename)
{
	struct nsinfo *nsi = (struct nsinfo *)dso__nsinfo_const(dso);

	if (nsinfo__need_setns(nsi) || !nsinfo__check_proc(nsi))
		return NULL;

	return filename_with_chroot(nsinfo__pid(nsi), filename);
}

static char *__dso__get_filename(struct dso *dso, const char *root_dir,
				 bool *decomp, enum dso_binary_type type,
				 struct nscookie *nsc, bool *nsentered)
{
	char *name = malloc(PATH_MAX);
	bool nsenter = nsc && nsentered && dso_binary_type__needs_ns(type);

	if (nsentered)
		*nsentered = false;
	*decomp = false;

	if (name == NULL)
		return NULL;

	/*
	 * Only DEBUGLINK accesses files when building the filename; defer
	 * mount namespace entry until after reading the filename for other
	 * types to skip empty namespace entries.
	 */
	if (nsenter && type == DSO_BINARY_TYPE__DEBUGLINK) {
		nsinfo__mountns_enter(dso__nsinfo(dso), nsc);
		*nsentered = true;
	}

	if (dso__read_binary_type_filename(dso, type, root_dir, name, PATH_MAX))
		goto out;

	if (nsenter && !*nsentered) {
		nsinfo__mountns_enter(dso__nsinfo(dso), nsc);
		*nsentered = true;
	}

	if (!is_regular_file(name)) {
		struct stat st;
		char *new_name;

		/*
		 * errno only reflects the failure reason when stat() itself
		 * failed: a successful stat() on a non-regular file (e.g. a
		 * directory) leaves a stale errno, which a previous failed
		 * iteration of the try_to_open_dso() fallback loop may have
		 * set to ENOENT.
		 */
		if (stat(name, &st) == 0 || errno != ENOENT ||
		    dso__nsinfo(dso) == NULL)
			goto out;

		new_name = dso__filename_with_chroot(dso, name);
		if (!new_name || !is_regular_file(new_name)) {
			free(new_name);
			goto out;
		}

		free(name);
		name = new_name;
	}

	if (dso__needs_decompress(dso)) {
		char newpath[KMOD_DECOMP_LEN];
		size_t len = sizeof(newpath);

		if (dso__decompress_kmodule_path(dso, name, newpath, len) < 0) {
			/*
			 * Use a standard errno value, not the negative custom
			 * DSO_LOAD_ERRNO stored in dso__load_errno(dso):
			 * try_to_open_dso_locked() computes fd = -errno, so a
			 * negative errno produces a positive fd that looks
			 * valid.
			 */
			errno = EIO;
			goto out;
		}

		/* empty pathname means file wasn't actually compressed */
		if (newpath[0] != '\0') {
			char *tmp = strdup(newpath);

			if (!tmp) {
				unlink(newpath);
				goto out;
			}
			free(name);
			name = tmp;
			*decomp = true;
		}
	}
	return name;

out:
	if (nsentered && *nsentered) {
		int saved_errno = errno;

		nsinfo__mountns_exit(nsc);
		*nsentered = false;
		errno = saved_errno;
	}
	free(name);
	return NULL;
}

char *dso__get_filename(struct dso *dso, const char *root_dir, bool *decomp,
			enum dso_binary_type type)
{
	return __dso__get_filename(dso, root_dir, decomp, type, NULL, NULL);
}

void dso__put_filename(struct dso *dso __maybe_unused, char *filename, bool decomp)
{
	if (decomp)
		unlink(filename);

	free(filename);
}

static void check_data_close(void);
static int close_entry_fd(struct dso_data_entry *entry, bool reset_size)
	__must_hold(&dso__data_open_lock)
{
	int fd = entry->fd;

	if (fd >= 0) {
		entry->fd = -1;
		WARN_ONCE(dso__data_open_cnt <= 0,
			  "DSO data fd counter out of bounds.");
		dso__data_open_cnt--;
	}
	if (reset_size && entry->type != DSO_BINARY_TYPE__OOL &&
	    entry->type != DSO_BINARY_TYPE__BPF_PROG_INFO)
		entry->file_size = 0;
	return fd;
}

static void close_data_fd(struct dso_data *dso_data, bool reset_size)
	__must_hold(&dso__data_open_lock)
{
	struct dso_data_entry *entry;
	int fds[4];
	bool more;

	do {
		int nr_fds = 0;

		more = false;
		down_write(&dso_data->lock);
		list_for_each_entry(entry, &dso_data->entries, node) {
			int fd;

			if (entry->fd >= 0 && nr_fds == (int)ARRAY_SIZE(fds)) {
				more = true;
				break;
			}
			fd = close_entry_fd(entry, reset_size);
			if (fd >= 0)
				fds[nr_fds++] = fd;
		}
		up_write(&dso_data->lock);

		for (int i = 0; i < nr_fds; i++)
			close(fds[i]);
	} while (more);

	list_del_init(&dso_data->open_entry);
}

/**
 * dso_close - Close DSO data file
 * @dso: dso object
 *
 * Close @dso's data file descriptor and updates
 * list/count of open DSO objects.
 */
static void close_dso(struct dso *dso) __must_hold(&dso__data_open_lock)
{
	close_data_fd(dso__data(dso), /*reset_size=*/true);
}

static void close_first_dso(void) __must_hold(&dso__data_open_lock)
{
	struct dso_data *dso_data;

	if (list_empty(&dso__data_open))
		return;

	dso_data = list_first_entry(&dso__data_open, struct dso_data, open_entry);
	/* Keep entry->file_size so cached pages stay reachable without reopen. */
	close_data_fd(dso_data, /*reset_size=*/false);
}

static rlim_t get_fd_limit(void)
{
	struct rlimit l;
	rlim_t limit = 0;

	/* Allow half of the current open fd limit. */
	if (getrlimit(RLIMIT_NOFILE, &l) == 0) {
		if (l.rlim_cur == RLIM_INFINITY)
			limit = l.rlim_cur;
		else
			limit = l.rlim_cur / 2;
	} else {
		pr_err("failed to get fd limit\n");
		limit = 1;
	}

	return limit;
}

static rlim_t fd_limit __guarded_by(&dso__data_open_lock);

/*
 * Used only by tests/dso-data.c to reset the environment
 * for tests. I dont expect we should change this during
 * standard runtime.
 */
void reset_fd_limit(void)
{
	/* Only called by single-threaded test setup. */
	context_unsafe(fd_limit = 0);
}

static bool may_cache_fd(void) __must_hold(&dso__data_open_lock)
{
	if (!fd_limit)
		fd_limit = get_fd_limit();

	if (fd_limit == RLIM_INFINITY)
		return true;

	return fd_limit > (rlim_t)(dso__data_open_cnt + 1);
}

/*
 * Check and close LRU dso if we crossed allowed limit
 * for opened dso file descriptors. The limit is half
 * of the RLIMIT_NOFILE files opened.
*/
static void check_data_close(void) __must_hold(&dso__data_open_lock)
{
	bool cache_fd = may_cache_fd();

	if (!cache_fd)
		close_first_dso();
}

/**
 * dso__data_close - Close DSO data file
 * @dso: dso object
 *
 * External interface to close @dso's data file descriptor.
 */
void dso__data_close(struct dso *dso)
{
	mutex_lock(&dso__data_open_lock);
	close_dso(dso);
	mutex_unlock(&dso__data_open_lock);
}

static int dso__find_binary_type_locked(struct dso *dso)
	__must_hold(dso__lock(dso))
{
	enum dso_binary_type binary_type_data[] = {
		DSO_BINARY_TYPE__BUILD_ID_CACHE,
		DSO_BINARY_TYPE__SYSTEM_PATH_DSO,
		dso__symtab_type(dso),
		DSO_BINARY_TYPE__NOT_FOUND,
	};
	enum dso_binary_type type;
	int i = 0;
	char *path;
	bool found = false;
	bool decomp = false;
	int saved_errno;

	if (dso__bintype_searched(dso))
		return dso__binary_type(dso);

	type = dso__binary_type(dso);
	switch (type) {
	case DSO_BINARY_TYPE__KALLSYMS:
	case DSO_BINARY_TYPE__GUEST_KALLSYMS:
	case DSO_BINARY_TYPE__VMLINUX:
	case DSO_BINARY_TYPE__GUEST_VMLINUX:
	case DSO_BINARY_TYPE__KCORE:
	case DSO_BINARY_TYPE__GUEST_KCORE:
		/* Nothing to do with kernel images */
		WARN_ON(!dso__kernel(dso));
		goto out;
	case DSO_BINARY_TYPE__BPF_PROG_INFO:
	case DSO_BINARY_TYPE__BPF_IMAGE:
	case DSO_BINARY_TYPE__OOL:
	case DSO_BINARY_TYPE__JAVA_JIT:
		/* Same for the special DSOs */
		goto out;
	case DSO_BINARY_TYPE__GUEST_KMODULE:
	case DSO_BINARY_TYPE__GUEST_KMODULE_COMP:
	case DSO_BINARY_TYPE__SYSTEM_PATH_KMODULE:
	case DSO_BINARY_TYPE__SYSTEM_PATH_KMODULE_COMP:
	case DSO_BINARY_TYPE__SYSTEM_PATH_DSO:
	case DSO_BINARY_TYPE__BUILD_ID_CACHE:
		/* We don't expect these are set; fall through */
	case DSO_BINARY_TYPE__NOT_FOUND:
		/* Let's find it out (for user DSOs or kernel modules) */
		break;
	case DSO_BINARY_TYPE__FEDORA_DEBUGINFO:
	case DSO_BINARY_TYPE__UBUNTU_DEBUGINFO:
	case DSO_BINARY_TYPE__MIXEDUP_UBUNTU_DEBUGINFO:
	case DSO_BINARY_TYPE__OPENEMBEDDED_DEBUGINFO:
	case DSO_BINARY_TYPE__BUILD_ID_CACHE_DEBUGINFO:
	case DSO_BINARY_TYPE__BUILDID_DEBUGINFO:
	case DSO_BINARY_TYPE__GNU_DEBUGDATA:
	case DSO_BINARY_TYPE__DEBUGLINK:
	default:
		/* Unexpected binary types (usually debug only) */
		break;
	}

	do {
		struct nscookie nsc;
		bool nsenter = false;

		type = binary_type_data[i++];

		errno = 0;
		path = __dso__get_filename(dso, "", &decomp, type, &nsc, &nsenter);
		if (path == NULL) {
			if (errno == EMFILE)
				goto open_err;
			continue;
		}

		errno = 0;
		found = filename__has_section(path, ".text");
		if (!found)
			saved_errno = errno;
		dso__put_filename(dso, path, decomp);
		if (nsenter)
			nsinfo__mountns_exit(&nsc);

		if (found)
			break;
		else if (saved_errno == EMFILE)
			goto open_err;

	} while (type != DSO_BINARY_TYPE__NOT_FOUND);

	dso__set_binary_type(dso, type);
out:
	dso__set_bintype_searched(dso);
	return type;

open_err:
	/* Too many open files.  Allow retry after closing one. */
	return -1;
}

#define FIND_MAX_RETRY  3
static int __dso__find_binary_type(struct dso *dso)
{
	int ret;
	int retry = 0;

again:
	mutex_lock(dso__lock(dso));
	ret = dso__find_binary_type_locked(dso);
	if (ret != -1) {
		RC_CHK_ACCESS(dso)->bintype_emfile_retries = 0;
		mutex_unlock(dso__lock(dso));
		return ret;
	}
	if (RC_CHK_ACCESS(dso)->bintype_emfile_retries >= FIND_MAX_RETRY) {
		dso__set_binary_type(dso, DSO_BINARY_TYPE__NOT_FOUND);
		dso__set_bintype_searched(dso);
		mutex_unlock(dso__lock(dso));
		return DSO_BINARY_TYPE__NOT_FOUND;
	}
	mutex_unlock(dso__lock(dso));

	if (retry++ < FIND_MAX_RETRY) {
		mutex_lock(&dso__data_open_lock);
		if (dso__data_open_cnt) {
			close_first_dso();
			mutex_unlock(&dso__data_open_lock);
			goto again;
		}
		mutex_unlock(&dso__data_open_lock);
	}

	mutex_lock(dso__lock(dso));
	if (!dso__bintype_searched(dso)) {
		if (RC_CHK_ACCESS(dso)->bintype_emfile_retries < FIND_MAX_RETRY) {
			RC_CHK_ACCESS(dso)->bintype_emfile_retries++;
		} else {
			dso__set_binary_type(dso, DSO_BINARY_TYPE__NOT_FOUND);
			dso__set_bintype_searched(dso);
		}
	}
	ret = dso__binary_type(dso);
	mutex_unlock(dso__lock(dso));

	return ret;
}
#undef FIND_MAX_RETRY

enum dso_binary_type dso__find_binary_type(struct dso *dso)
{
	if (dso__bintype_searched(dso))
		return dso__binary_type(dso);

	return __dso__find_binary_type(dso);
}

static void dso_data__set_status(struct dso *dso, enum dso_binary_type type,
				 enum dso_data_status status)
{
	u32 bit;

	_Static_assert(DSO_BINARY_TYPE__NOT_FOUND < 32,
		       "DSO binary types must fit in 32-bit status masks");

	if ((unsigned int)type >= 32)
		return;

	bit = 1U << type;
	if (status == DSO_DATA_STATUS_ERROR) {
		atomic_fetch_or_explicit(&dso__data(dso)->status_error, bit,
					 memory_order_relaxed);
		atomic_fetch_and_explicit(&dso__data(dso)->status_ok, ~bit,
					  memory_order_relaxed);
	} else if (status == DSO_DATA_STATUS_OK) {
		atomic_fetch_or_explicit(&dso__data(dso)->status_ok, bit,
					 memory_order_relaxed);
		atomic_fetch_and_explicit(&dso__data(dso)->status_error, ~bit,
					  memory_order_relaxed);
	} else {
		atomic_fetch_and_explicit(&dso__data(dso)->status_ok, ~bit,
					  memory_order_relaxed);
		atomic_fetch_and_explicit(&dso__data(dso)->status_error, ~bit,
					  memory_order_relaxed);
	}
}

static int set_open_status(struct dso *dso, struct dso_data_entry *entry, int fd)
	__must_hold(&dso__data_open_lock)
{
	enum dso_data_status status;

	if (fd >= 0) {
		entry->emfile_retries = 0;
		status = DSO_DATA_STATUS_OK;
	} else if (fd == -EMFILE &&
		   entry->emfile_retries < DSO_DATA_EMFILE_MAX_RETRIES) {
		entry->emfile_retries++;
		status = DSO_DATA_STATUS_UNKNOWN;
	} else {
		status = DSO_DATA_STATUS_ERROR;
	}

	dso_data__set_status(dso, entry->type, status);

	return fd >= 0 ? 0 : fd;
}

static int register_open_fd(struct dso *dso, struct dso_data_entry *entry, int fd)
	__must_hold(&dso__data_open_lock)
{
	/*
	 * Check if adding the new descriptor crosses the allowed open DSO
	 * limit before updating entry->fd or dso__data_open.
	 */
	check_data_close();
	entry->fd = fd;
	dso__list_add(dso);
	return set_open_status(dso, entry, fd);
}

typedef int (*try_open_fn)(struct dso *dso, struct machine *machine,
			   struct dso_data_entry *entry);

static int try_to_open_dso_locked(struct dso *dso, struct machine *machine,
				  struct dso_data_entry *entry)
	__must_hold(dso__lock(dso))
	__must_hold(&dso__data_open_lock)
{
	struct nscookie nsc;
	bool nsenter = dso_binary_type__needs_ns(entry->type);
	bool decomp = false;
	char *name;
	int fd;

	if (entry->fd >= 0)
		return 0;

	if (nsenter)
		nsinfo__mountns_enter(dso__nsinfo(dso), &nsc);
	do {
		errno = 0;
		name = dso__get_filename(dso, machine ? machine->root_dir : "",
					 &decomp, entry->type);
		if (!name) {
			fd = errno ? -errno : -ENOENT;
			if (fd != -EMFILE || !dso__data_open_cnt)
				break;
			close_first_dso();
			continue;
		}
		do {
			fd = do_open_once(name);
			if (fd != -EMFILE || !dso__data_open_cnt)
				break;
			close_first_dso();
		} while (1);
		dso__put_filename(dso, name, decomp);
		break;
	} while (1);
	if (nsenter)
		nsinfo__mountns_exit(&nsc);

	if (fd >= 0)
		return register_open_fd(dso, entry, fd);
	return set_open_status(dso, entry, fd);
}

static int try_to_open_dso(struct dso *dso, struct machine *machine,
			   struct dso_data_entry *entry)
	__must_hold(&dso__data_open_lock)
{
	int ret;

	if (entry->fd >= 0)
		return 0;

	/*
	 * Keep lock ordering as dso__lock() -> dso__data_open_lock.  Re-acquire
	 * both in canonical order so waiting threads re-check entry->fd instead
	 * of opening duplicates, and unlock dso__lock() while keeping
	 * dso__data_open_lock held so entry->fd cannot be evicted on return.
	 */
	mutex_unlock(&dso__data_open_lock);
	mutex_lock(dso__lock(dso));
	mutex_lock(&dso__data_open_lock);

	if (dso__data_status(dso, entry->type) == DSO_DATA_STATUS_ERROR)
		ret = -1;
	else
		ret = try_to_open_dso_locked(dso, machine, entry);

	mutex_unlock(dso__lock(dso));
	return ret;
}

bool dso__data_is_open(struct dso *dso, enum dso_binary_type type)
{
	struct dso_data_entry *entry;
	bool open;

	mutex_lock(&dso__data_open_lock);
	down_read(&dso__data(dso)->lock);
	entry = dso_data__find_entry(dso, type);
	open = entry && entry->fd >= 0;
	up_read(&dso__data(dso)->lock);
	mutex_unlock(&dso__data_open_lock);

	return open;
}

/**
 * dso__data_get_fd - Get dso's data file descriptor
 * @dso: dso object
 * @machine: machine object
 * @type: binary type of DSO data file
 * @fd: pointer to store file descriptor
 *
 * External interface to find dso's file for @type, open it and
 * returns file descriptor.  It should be paired with
 * dso__data_put_fd() if it returns true.
 */
bool dso__data_get_fd(struct dso *dso, struct machine *machine,
		      enum dso_binary_type type, int *fd)
	__cond_acquires(true, &dso__data_open_lock)
{
	struct dso_data_entry *entry;

	*fd = -1;
	if (type == DSO_BINARY_TYPE__NOT_FOUND ||
	    dso__data_status(dso, type) == DSO_DATA_STATUS_ERROR)
		return false;

	mutex_lock(&dso__data_open_lock);

	if (dso__data_status(dso, type) == DSO_DATA_STATUS_ERROR)
		goto out_unlock;

	entry = dso_data__get_entry(dso, type);
	if (!entry)
		goto out_unlock;

	if (try_to_open_dso(dso, machine, entry) < 0)
		goto out_unlock;

	*fd = entry->fd;
	if (*fd >= 0)
		return true;

out_unlock:
	mutex_unlock(&dso__data_open_lock);
	return false;
}

void dso__data_put_fd(struct dso *dso __maybe_unused)
{
	mutex_unlock(&dso__data_open_lock);
}

bool dso__data_status_seen(struct dso *dso, enum dso_data_status_seen by)
{
	u32 flag = 1 << by;

	if (dso__data(dso)->status_seen & flag)
		return true;

	dso__data(dso)->status_seen |= flag;

	return false;
}

enum dso_data_status dso__data_status(struct dso *dso,
				      enum dso_binary_type type)
{
	u32 bit;

	if ((unsigned int)type >= 32)
		return DSO_DATA_STATUS_UNKNOWN;

	bit = 1U << type;
	if (atomic_load_explicit(&dso__data(dso)->status_error,
				 memory_order_relaxed) & bit)
		return DSO_DATA_STATUS_ERROR;
	if (atomic_load_explicit(&dso__data(dso)->status_ok,
				 memory_order_relaxed) & bit)
		return DSO_DATA_STATUS_OK;
	return DSO_DATA_STATUS_UNKNOWN;
}

#ifdef HAVE_LIBBPF_SUPPORT
static ssize_t bpf_read(struct dso *dso, struct dso_data_entry *entry,
			u64 offset, char *data)
{
	struct bpf_prog_info_node *node;
	ssize_t size = DSO__DATA_CACHE_SIZE;
	struct dso_bpf_prog *dso_bpf_prog = dso__bpf_prog(dso);
	u64 len;
	u8 *buf;

	node = perf_env__find_bpf_prog_info(dso_bpf_prog->env, dso_bpf_prog->id);
	if (!node || !node->info_linear) {
		dso_data__set_status(dso, entry->type, DSO_DATA_STATUS_ERROR);
		return -1;
	}

	/* jited_prog_insns is only valid if bpil_offs_to_addr() converted it */
	if (!(node->info_linear->arrays & (1UL << PERF_BPIL_JITED_INSNS))) {
		dso_data__set_status(dso, entry->type, DSO_DATA_STATUS_ERROR);
		return -1;
	}

	len = node->info_linear->info.jited_prog_len;
	buf = (u8 *)(uintptr_t)node->info_linear->info.jited_prog_insns;

	if (offset >= len)
		return -1;

	size = (ssize_t)min(len - offset, (u64)size);
	memcpy(data, buf + offset, size);
	return size;
}

static int bpf_size(struct dso *dso, enum dso_binary_type type,
		    struct dso_data_entry **entry_out, u64 *size_out)
{
	struct bpf_prog_info_node *node;
	struct dso_bpf_prog *dso_bpf_prog = dso__bpf_prog(dso);
	struct dso_data_entry *entry;

	entry = dso_data__get_entry(dso, type);
	if (!entry)
		return -ENOMEM;

	node = perf_env__find_bpf_prog_info(dso_bpf_prog->env, dso_bpf_prog->id);
	if (!node || !node->info_linear) {
		dso_data__set_status(dso, type, DSO_DATA_STATUS_ERROR);
		return -1;
	}

	*size_out = node->info_linear->info.jited_prog_len;
	down_write(&dso__data(dso)->lock);
	entry->file_size = *size_out;
	up_write(&dso__data(dso)->lock);
	*entry_out = entry;
	return 0;
}
#endif // HAVE_LIBBPF_SUPPORT

static void dso_cache__free_entry(struct dso_data_entry *entry)
{
	struct rb_root *root = &entry->cache;
	struct rb_node *next = rb_first(root);

	while (next) {
		struct dso_cache *cache;

		cache = rb_entry(next, struct dso_cache, rb_node);
		next = rb_next(&cache->rb_node);
		rb_erase(&cache->rb_node, root);
		free(cache);
	}
}

static void dso_cache__free(struct dso *dso)
{
	struct dso_data_entry *entry, *tmp;

	down_write(&dso__data(dso)->lock);
	list_for_each_entry_safe(entry, tmp, &dso__data(dso)->entries, node) {
		dso_cache__free_entry(entry);
		list_del(&entry->node);
		free(entry);
	}
	up_write(&dso__data(dso)->lock);
}

static struct dso_cache *
__dso_cache__find_locked(struct dso *dso __maybe_unused,
			 struct dso_data_entry *entry, u64 offset)
	__must_hold_shared(&dso__data(dso)->lock)
{
	const struct rb_root *root = &entry->cache;
	struct rb_node * const *p = &root->rb_node;
	const struct rb_node *parent = NULL;
	struct dso_cache *cache;

	while (*p != NULL) {
		u64 end;

		parent = *p;
		cache = rb_entry(parent, struct dso_cache, rb_node);
		end = cache->offset + DSO__DATA_CACHE_SIZE;

		if (offset < cache->offset)
			p = &(*p)->rb_left;
		else if (offset >= end)
			p = &(*p)->rb_right;
		else
			return cache;
	}
	return NULL;
}

static struct dso_cache *__dso_cache__find(struct dso *dso,
					   struct dso_data_entry *entry,
					   u64 offset)
{
	struct dso_cache *cache;

	down_read(&dso__data(dso)->lock);
	cache = __dso_cache__find_locked(dso, entry, offset);
	up_read(&dso__data(dso)->lock);
	return cache;
}

static struct dso_cache *
dso_cache__insert(struct dso *dso, struct dso_data_entry *entry,
		  struct dso_cache *new)
{
	struct rb_root *root = &entry->cache;
	struct rb_node **p = &root->rb_node;
	struct rb_node *parent = NULL;
	struct dso_cache *cache;
	u64 offset = new->offset;

	down_write(&dso__data(dso)->lock);
	while (*p != NULL) {
		u64 end;

		parent = *p;
		cache = rb_entry(parent, struct dso_cache, rb_node);
		end = cache->offset + DSO__DATA_CACHE_SIZE;

		if (offset < cache->offset)
			p = &(*p)->rb_left;
		else if (offset >= end)
			p = &(*p)->rb_right;
		else
			goto out;
	}

	rb_link_node(&new->rb_node, parent, p);
	rb_insert_color(&new->rb_node, root);

	cache = NULL;
out:
	up_write(&dso__data(dso)->lock);
	return cache;
}

static ssize_t dso_cache__memcpy(struct dso_cache *cache, u64 offset, u8 *data,
				 u64 size, bool out)
{
	u64 cache_offset = offset - cache->offset;
	u64 cache_size;

	/*
	 * The RB tree matches using DSO__DATA_CACHE_SIZE, but a short
	 * pread may leave cache->size smaller.  For a regular file a
	 * short pread only happens at end-of-file, so an offset past
	 * the valid data is EOF: return 0, matching what a direct
	 * pread() at that offset would return, and cached_io() then
	 * stops its read loop.
	 */
	if (cache_offset >= cache->size)
		return 0;

	cache_size = min(cache->size - cache_offset, size);

	if (out)
		memcpy(data, cache->data + cache_offset, cache_size);
	else
		memcpy(cache->data + cache_offset, data, cache_size);
	return cache_size;
}

static ssize_t file_read(struct dso *dso, struct machine *machine,
			 struct dso_data_entry *entry, u64 offset, char *data,
			 try_open_fn try_open)
{
	ssize_t ret;

	mutex_lock(&dso__data_open_lock);

	/*
	 * entry->fd might be closed if other thread opened another
	 * file (dso) due to open file limit (RLIMIT_NOFILE).
	 */
	ret = try_open(dso, machine, entry);
	if (ret < 0)
		goto out;

	ret = pread(entry->fd, data, DSO__DATA_CACHE_SIZE, offset);
out:
	mutex_unlock(&dso__data_open_lock);
	return ret;
}

static struct dso_cache *dso_cache__populate(struct dso *dso,
					     struct machine *machine,
					     struct dso_data_entry *entry,
					     u64 offset, ssize_t *ret,
					     try_open_fn try_open)
{
	u64 cache_offset = offset & DSO__DATA_CACHE_MASK;
	struct dso_cache *cache;
	struct dso_cache *old;

	cache = zalloc(sizeof(*cache) + DSO__DATA_CACHE_SIZE);
	if (!cache) {
		*ret = -ENOMEM;
		return NULL;
	}
#ifdef HAVE_LIBBPF_SUPPORT
	if (entry->type == DSO_BINARY_TYPE__BPF_PROG_INFO)
		*ret = bpf_read(dso, entry, cache_offset, cache->data);
	else
#endif
	if (entry->type == DSO_BINARY_TYPE__OOL)
		*ret = DSO__DATA_CACHE_SIZE;
	else
		*ret = file_read(dso, machine, entry, cache_offset, cache->data,
				 try_open);

	if (*ret <= 0) {
		free(cache);
		return NULL;
	}

	cache->offset = cache_offset;
	cache->size   = *ret;

	old = dso_cache__insert(dso, entry, cache);
	if (old) {
		/* we lose the race */
		free(cache);
		cache = old;
	}

	return cache;
}

static struct dso_cache *dso_cache__find(struct dso *dso,
					 struct machine *machine,
					 struct dso_data_entry *entry,
					 u64 offset,
					 ssize_t *ret,
					 try_open_fn try_open)
{
	struct dso_cache *cache = __dso_cache__find(dso, entry, offset);

	return cache ? cache : dso_cache__populate(dso, machine, entry, offset,
						   ret, try_open);
}

static ssize_t dso_cache_io(struct dso *dso, struct machine *machine,
			    struct dso_data_entry *entry, u64 offset,
			    u8 *data, ssize_t size, bool out,
			    try_open_fn try_open)
{
	struct dso_cache *cache;
	ssize_t ret = 0;

	cache = dso_cache__find(dso, machine, entry, offset, &ret, try_open);
	if (!cache)
		return ret;

	return dso_cache__memcpy(cache, offset, data, size, out);
}

/*
 * Reads and caches dso data DSO__DATA_CACHE_SIZE size chunks
 * in the rb_tree. Any read to already cached data is served
 * by cached data. Writes update the cache only, not the backing file.
 */
static ssize_t cached_io(struct dso *dso, struct machine *machine,
			 struct dso_data_entry *entry, u64 offset,
			 u8 *data, ssize_t size, bool out,
			 try_open_fn try_open)
{
	ssize_t r = 0;
	u8 *p = data;

	do {
		ssize_t ret;

		ret = dso_cache_io(dso, machine, entry, offset, p, size, out,
				   try_open);
		/* Keep the data already copied from earlier pages. */
		if (ret < 0)
			return r ? r : ret;

		/* Reached EOF, return what we have. */
		if (!ret)
			break;

		BUG_ON(ret > size);

		r      += ret;
		p      += ret;
		offset += ret;
		size   -= ret;

	} while (size);

	return r;
}

static int file_size(struct dso *dso, struct machine *machine,
		     enum dso_binary_type type,
		     struct dso_data_entry **entry_out, u64 *size_out,
		     try_open_fn try_open)
{
	int ret = 0;
	struct stat st;
	struct dso_data_entry *entry;
	u64 size;

	mutex_lock(&dso__data_open_lock);

	if (dso__data_status(dso, type) == DSO_DATA_STATUS_ERROR) {
		ret = -1;
		goto out;
	}

	entry = dso_data__get_entry(dso, type);
	if (!entry) {
		ret = -ENOMEM;
		goto out;
	}

	down_read(&dso__data(dso)->lock);
	size = entry->file_size;
	up_read(&dso__data(dso)->lock);

	if (size) {
		*entry_out = entry;
		*size_out = size;
		goto out;
	}

	/*
	 * entry->fd might be closed if other thread opened another
	 * file (dso) due to open file limit (RLIMIT_NOFILE).
	 */
	ret = try_open(dso, machine, entry);
	if (ret < 0)
		goto out;

	if (fstat(entry->fd, &st) < 0) {
		ret = -errno;
		pr_err("dso cache fstat failed: %m\n");
		dso_data__set_status(dso, type, DSO_DATA_STATUS_ERROR);
		goto out;
	}
	*size_out = st.st_size;
	down_write(&dso__data(dso)->lock);
	entry->file_size = *size_out;
	up_write(&dso__data(dso)->lock);
	*entry_out = entry;

out:
	mutex_unlock(&dso__data_open_lock);
	return ret;
}

static int __dso__data_file_size(struct dso *dso, struct machine *machine,
				 enum dso_binary_type type,
				 struct dso_data_entry **entry_out,
				 u64 *size_out, try_open_fn try_open)
{
	struct dso_data_entry *entry;
	u64 size = 0;

	if (type == DSO_BINARY_TYPE__NOT_FOUND ||
	    dso__data_status(dso, type) == DSO_DATA_STATUS_ERROR)
		return -1;

	down_read(&dso__data(dso)->lock);
	entry = dso_data__find_entry(dso, type);
	if (entry)
		size = entry->file_size;
	up_read(&dso__data(dso)->lock);

	if (entry && size) {
		*entry_out = entry;
		*size_out = size;
		return 0;
	}

#ifdef HAVE_LIBBPF_SUPPORT
	if (type == DSO_BINARY_TYPE__BPF_PROG_INFO)
		return bpf_size(dso, type, entry_out, size_out);
#endif
	return file_size(dso, machine, type, entry_out, size_out, try_open);
}

int dso__data_set_file_size(struct dso *dso, enum dso_binary_type type,
			    u64 size)
{
	struct dso_data_entry *entry;

	entry = dso_data__get_entry(dso, type);
	if (!entry)
		return -ENOMEM;

	down_write(&dso__data(dso)->lock);
	entry->file_size = size;
	up_write(&dso__data(dso)->lock);
	return 0;
}

/**
 * dso__data_size - Return dso data size
 * @dso: dso object
 * @machine: machine object
 * @type: binary type of DSO data file
 *
 * Return: dso data size
 */
off_t dso__data_size(struct dso *dso, struct machine *machine,
		     enum dso_binary_type type)
{
	struct dso_data_entry *entry;
	u64 size = 0;

	if (__dso__data_file_size(dso, machine, type, &entry, &size,
				  try_to_open_dso))
		return -1;

	/* For now just estimate dso data size is close to file size */
	return size;
}

/**
 * dso__data_size_locked - Return dso data size with dso__lock() held
 * @dso: dso object
 * @machine: machine object
 * @type: binary type of DSO data file
 *
 * Same as dso__data_size(), for callers already holding dso__lock(@dso).
 *
 * Return: dso data size
 */
off_t dso__data_size_locked(struct dso *dso, struct machine *machine,
			    enum dso_binary_type type)
	__must_hold(dso__lock(dso))
{
	struct dso_data_entry *entry;
	u64 size = 0;

	if (__dso__data_file_size(dso, machine, type, &entry, &size,
				  try_to_open_dso_locked))
		return -1;

	return size;
}

static ssize_t data_read_write_offset(struct dso *dso, struct machine *machine,
				      enum dso_binary_type type, u64 offset,
				      u8 *data, ssize_t size, bool out,
				      try_open_fn try_open)
{
	struct dso_data_entry *entry = NULL;
	u64 fsize = 0;

	if (size < 0)
		return -1;

	if (type == DSO_BINARY_TYPE__NOT_FOUND ||
	    dso__data_status(dso, type) == DSO_DATA_STATUS_ERROR)
		return -1;

	if (out && size) {
		struct dso_cache *cache;
		ssize_t r = 0, ret;

		down_read(&dso__data(dso)->lock);
		entry = dso_data__find_entry(dso, type);
		if (entry && entry->file_size) {
			if (offset > entry->file_size || offset + size < offset) {
				up_read(&dso__data(dso)->lock);
				return -1;
			}
			if ((u64)size > entry->file_size - offset)
				size = entry->file_size - offset;
			while (size) {
				cache = __dso_cache__find_locked(dso, entry,
								 offset);
				if (!cache)
					break;
				ret = dso_cache__memcpy(cache, offset, data,
							size, true);
				if (!ret) {
					up_read(&dso__data(dso)->lock);
					return r;
				}
				if (WARN_ON_ONCE(ret > size)) {
					up_read(&dso__data(dso)->lock);
					return -1;
				}
				r += ret;
				data += ret;
				offset += ret;
				size -= ret;
			}
			up_read(&dso__data(dso)->lock);
			if (!size)
				return r;
			ret = cached_io(dso, machine, entry, offset, data, size,
					true, try_open);
			/* Keep the cached data if a later page fails. */
			if (ret < 0)
				return r ? r : ret;
			return r + ret;
		}
		up_read(&dso__data(dso)->lock);
	}

	if (__dso__data_file_size(dso, machine, type, &entry, &fsize, try_open))
		return -1;

	/* Check the offset sanity. */
	if (offset > fsize || offset + size < offset)
		return -1;

	if ((u64)size > fsize - offset)
		size = fsize - offset;
	if (!size)
		return 0;

	return cached_io(dso, machine, entry, offset, data, size, out, try_open);
}

/**
 * dso__data_read_offset - Read data from dso file offset
 * @dso: dso object
 * @machine: machine object
 * @type: binary type of DSO data file
 * @offset: file offset
 * @data: buffer to store data
 * @size: size of the @data buffer
 *
 * External interface to read data from dso file offset. Open
 * dso data file and use cached_read to get the data.
 */
ssize_t dso__data_read_offset(struct dso *dso, struct machine *machine,
			      enum dso_binary_type type,
			      u64 offset, u8 *data, ssize_t size)
{
	return data_read_write_offset(dso, machine, type, offset, data, size,
				      true, try_to_open_dso);
}

/**
 * dso__data_read_offset_locked - Read data from dso file offset with dso__lock() held
 * @dso: dso object
 * @machine: machine object
 * @type: binary type of DSO data file
 * @offset: file offset
 * @data: buffer to store data
 * @size: size of the @data buffer
 *
 * Same as dso__data_read_offset(), for callers already holding dso__lock(@dso).
 */
ssize_t dso__data_read_offset_locked(struct dso *dso, struct machine *machine,
				     enum dso_binary_type type,
				     u64 offset, u8 *data, ssize_t size)
	__must_hold(dso__lock(dso))
{
	return data_read_write_offset(dso, machine, type, offset, data, size,
				      true, try_to_open_dso_locked);
}

/**
 * dso__data_pread_locked - Read from cached dso fd without filling data cache
 * @dso: dso object
 * @machine: machine object
 * @type: binary type of DSO data file
 * @offset: file offset
 * @data: buffer to store data
 * @size: size of the @data buffer
 *
 * Open or reuse the cached file descriptor for @type while holding
 * dso__lock(@dso) and read directly with pread() without populating the DSO
 * data cache.  Intended for large one-time reads such as bulk symbol loading.
 */
ssize_t dso__data_pread_locked(struct dso *dso, struct machine *machine,
			       enum dso_binary_type type,
			       u64 offset, u8 *data, ssize_t size)
	__must_hold(dso__lock(dso))
{
	struct dso_data_entry *entry;
	ssize_t ret;

	if (size <= 0)
		return size < 0 ? -1 : 0;

	if (type == DSO_BINARY_TYPE__NOT_FOUND ||
	    dso__data_status(dso, type) == DSO_DATA_STATUS_ERROR)
		return -1;

	mutex_lock(&dso__data_open_lock);
	if (dso__data_status(dso, type) == DSO_DATA_STATUS_ERROR) {
		ret = -1;
		goto out;
	}

	entry = dso_data__get_entry(dso, type);
	if (!entry) {
		ret = -ENOMEM;
		goto out;
	}

	ret = try_to_open_dso_locked(dso, machine, entry);
	if (ret < 0)
		goto out;

	ret = pread(entry->fd, data, size, offset);
	if (ret < 0)
		ret = -errno;
out:
	mutex_unlock(&dso__data_open_lock);
	return ret;
}

static enum dso_swap_type dso_swap_type__from_elf_data(unsigned char eidata)
{
	static const unsigned int endian = 1;

	switch (eidata) {
	case ELFDATA2LSB:
		/* We are big endian, DSO is little endian. */
		return (*(unsigned char const *)&endian != 1) ? DSO_SWAP__YES : DSO_SWAP__NO;
	case ELFDATA2MSB:
		/* We are little endian, DSO is big endian. */
		return (*(unsigned char const *)&endian != 0) ? DSO_SWAP__YES : DSO_SWAP__NO;
	default:
		return DSO_SWAP__UNSET;
	}
}

/* Reads e_machine from fd, optionally caching data in dso. */
uint16_t dso__read_e_machine_endian(struct dso *optional_dso, int fd, uint32_t *e_flags,
				    bool *is_big_endian)
{
	uint16_t e_machine = EM_NONE;
	unsigned char e_ident[EI_NIDENT];
	enum dso_swap_type swap_type;
	bool need_e_flags;

	if (e_flags)
		*e_flags = 0;

	{
		_Static_assert(offsetof(Elf32_Ehdr, e_ident) == 0, "Unexpected offset");
		_Static_assert(offsetof(Elf64_Ehdr, e_ident) == 0, "Unexpected offset");
	}
	if (pread(fd, &e_ident, sizeof(e_ident), 0) != sizeof(e_ident))
		return EM_NONE; // Read failed.

	if (memcmp(e_ident, ELFMAG, SELFMAG) != 0)
		return EM_NONE; // Not an ELF file.

	if (e_ident[EI_CLASS] == ELFCLASSNONE || e_ident[EI_CLASS] >= ELFCLASSNUM)
		return EM_NONE; // Bad ELF class (32 or 64-bit objects).

	if (e_ident[EI_VERSION] != EV_CURRENT)
		return EM_NONE; // Bad ELF version.

	swap_type = dso_swap_type__from_elf_data(e_ident[EI_DATA]);
	if (swap_type == DSO_SWAP__UNSET)
		return EM_NONE; // Bad ELF data encoding.

	if (is_big_endian)
		*is_big_endian = (e_ident[EI_DATA] == ELFDATA2MSB);

	/* Cache the need for swapping. */
	if (optional_dso) {
		assert(dso__needs_swap(optional_dso) == DSO_SWAP__UNSET ||
		       dso__needs_swap(optional_dso) == swap_type);
		dso__set_needs_swap(optional_dso, swap_type);
	}

	{
		_Static_assert(offsetof(Elf32_Ehdr, e_machine) == 18, "Unexpected offset");
		_Static_assert(offsetof(Elf64_Ehdr, e_machine) == 18, "Unexpected offset");
	}
	if (pread(fd, &e_machine, sizeof(e_machine), 18) != sizeof(e_machine))
		return EM_NONE; // e_machine read failed.

	e_machine = DSO_SWAP_TYPE__SWAP(swap_type, uint16_t, e_machine);
	if (e_machine >= EM_NUM)
		return EM_NONE; // Bad ELF machine number.

#ifdef NDEBUG
	/* In production code the e_flags are only needed on CSKY. */
	need_e_flags = e_flags && e_machine == EM_CSKY;
#else
	/* Debug code will always read the e_flags. */
	need_e_flags = e_flags != NULL;
#endif
	if (need_e_flags) {
		off_t offset = e_ident[EI_CLASS] == ELFCLASS32
			? offsetof(Elf32_Ehdr, e_flags)
			: offsetof(Elf64_Ehdr, e_flags);

		if (pread(fd, e_flags, sizeof(*e_flags), offset) != sizeof(*e_flags)) {
			*e_flags = 0;
			return EM_NONE; // e_flags read failed.
		}
	}
	return e_machine;
}

uint16_t dso__e_machine_endian(struct dso *dso, struct machine *machine, uint32_t *e_flags,
			       bool *is_big_endian)
{
	uint16_t e_machine = EM_NONE;
	enum dso_binary_type dbt = dso__find_binary_type(dso);
	int fd;

	switch (dbt) {
	case DSO_BINARY_TYPE__KALLSYMS:
	case DSO_BINARY_TYPE__GUEST_KALLSYMS:
	case DSO_BINARY_TYPE__VMLINUX:
	case DSO_BINARY_TYPE__GUEST_VMLINUX:
	case DSO_BINARY_TYPE__GUEST_KMODULE:
	case DSO_BINARY_TYPE__GUEST_KMODULE_COMP:
	case DSO_BINARY_TYPE__SYSTEM_PATH_KMODULE:
	case DSO_BINARY_TYPE__SYSTEM_PATH_KMODULE_COMP:
	case DSO_BINARY_TYPE__KCORE:
	case DSO_BINARY_TYPE__GUEST_KCORE:
	case DSO_BINARY_TYPE__BPF_PROG_INFO:
	case DSO_BINARY_TYPE__BPF_IMAGE:
	case DSO_BINARY_TYPE__OOL:
	case DSO_BINARY_TYPE__JAVA_JIT:
		if (is_big_endian) {
			*is_big_endian = perf_arch_is_big_endian(
				machine && machine->env ? perf_env__arch(machine->env) : NULL);
		}
		return perf_env__e_machine(machine ? machine->env : NULL, e_flags);
	case DSO_BINARY_TYPE__DEBUGLINK:
	case DSO_BINARY_TYPE__BUILD_ID_CACHE:
	case DSO_BINARY_TYPE__BUILD_ID_CACHE_DEBUGINFO:
	case DSO_BINARY_TYPE__GNU_DEBUGDATA:
	case DSO_BINARY_TYPE__SYSTEM_PATH_DSO:
	case DSO_BINARY_TYPE__OPENEMBEDDED_DEBUGINFO:
	case DSO_BINARY_TYPE__FEDORA_DEBUGINFO:
	case DSO_BINARY_TYPE__UBUNTU_DEBUGINFO:
	case DSO_BINARY_TYPE__MIXEDUP_UBUNTU_DEBUGINFO:
	case DSO_BINARY_TYPE__BUILDID_DEBUGINFO:
		break;
	case DSO_BINARY_TYPE__NOT_FOUND:
	default:
		if (e_flags)
			*e_flags = 0;
		return EM_NONE;
	}

	if (dso__data_get_fd(dso, machine, dbt, &fd)) {
		e_machine = dso__read_e_machine_endian(dso, fd, e_flags, is_big_endian);
		dso__data_put_fd(dso);
	} else if (e_flags) {
		*e_flags = 0;
	}

	return e_machine;
}

/**
 * dso__data_read_addr - Read data from dso address
 * @dso: dso object
 * @map: map object
 * @machine: machine object
 * @type: binary type of DSO data file
 * @addr: virtual memory address
 * @data: buffer to store data
 * @size: size of the @data buffer
 *
 * External interface to read data from dso address.
 */
ssize_t dso__data_read_addr(struct dso *dso, struct map *map,
			    struct machine *machine, enum dso_binary_type type,
			    u64 addr, u8 *data, ssize_t size)
{
	u64 offset = map__map_ip(map, addr);

	return dso__data_read_offset(dso, machine, type,
				     offset, data, size);
}

/**
 * dso__data_write_cache_offs - Write data to dso data cache at file offset
 * @dso: dso object
 * @machine: machine object
 * @type: binary type of DSO data file
 * @offset: file offset
 * @data: buffer to write
 * @size: size of the @data buffer
 *
 * Write into the dso file data cache, but do not change the file itself.
 */
ssize_t dso__data_write_cache_offs(struct dso *dso, struct machine *machine,
				   enum dso_binary_type type, u64 offset,
				   const u8 *data_in, ssize_t size)
{
	u8 *data = (u8 *)data_in; /* cast away const to use same fns for r/w */

	return data_read_write_offset(dso, machine, type, offset, data, size,
				      false, try_to_open_dso);
}

/**
 * dso__data_write_cache_addr - Write data to dso data cache at dso address
 * @dso: dso object
 * @map: map object
 * @machine: machine object
 * @type: binary type of DSO data file
 * @addr: virtual memory address
 * @data: buffer to write
 * @size: size of the @data buffer
 *
 * External interface to write into the dso file data cache, but do not change
 * the file itself.
 */
ssize_t dso__data_write_cache_addr(struct dso *dso, struct map *map,
				   struct machine *machine,
				   enum dso_binary_type type, u64 addr,
				   const u8 *data, ssize_t size)
{
	u64 offset = map__map_ip(map, addr);

	return dso__data_write_cache_offs(dso, machine, type, offset, data, size);
}

struct map *dso__new_map(const char *name)
{
	struct map *map = NULL;
	struct dso *dso = dso__new(name);

	if (dso) {
		map = map__new2(0, dso);
		dso__put(dso);
	}

	return map;
}

struct dso *machine__findnew_kernel(struct machine *machine, const char *name,
				    const char *short_name, int dso_type)
{
	/*
	 * The kernel dso could be created by build_id processing.
	 */
	struct dso *dso = machine__findnew_dso(machine, name);

	/*
	 * We need to run this in all cases, since during the build_id
	 * processing we had no idea this was the kernel dso.
	 */
	if (dso != NULL) {
		dso__set_short_name(dso, short_name, false);
		dso__set_kernel(dso, dso_type);
	}

	return dso;
}

static void __dso__set_long_name_id(struct dso *dso, const char *name, bool name_allocated)
{
	if (dso__long_name_allocated(dso))
		free((char *)dso__long_name(dso));

	RC_CHK_ACCESS(dso)->long_name = name;
	RC_CHK_ACCESS(dso)->long_name_len = strlen(name);
	dso__set_long_name_allocated(dso, name_allocated);
}

static void dso__set_long_name_id(struct dso *dso, const char *name, bool name_allocated)
{
	struct dsos *dsos = dso__dsos(dso);

	if (name == NULL)
		return;

	if (dsos) {
		/*
		 * Need to avoid re-sorting the dsos breaking by non-atomically
		 * renaming the dso.
		 */
		down_write(&dsos->lock);
		__dso__set_long_name_id(dso, name, name_allocated);
		dsos->sorted = false;
		up_write(&dsos->lock);
	} else {
		__dso__set_long_name_id(dso, name, name_allocated);
	}
}

static int __dso_id__cmp(const struct dso_id *a, const struct dso_id *b)
{
	if (a->mmap2_valid && b->mmap2_valid) {
		if (a->maj > b->maj) return -1;
		if (a->maj < b->maj) return 1;

		if (a->min > b->min) return -1;
		if (a->min < b->min) return 1;

		if (a->ino > b->ino) return -1;
		if (a->ino < b->ino) return 1;
	}
	if (a->mmap2_ino_generation_valid && b->mmap2_ino_generation_valid) {
		if (a->ino_generation > b->ino_generation) return -1;
		if (a->ino_generation < b->ino_generation) return 1;
	}
	if (build_id__is_defined(&a->build_id) && build_id__is_defined(&b->build_id)) {
		if (a->build_id.size != b->build_id.size)
			return a->build_id.size < b->build_id.size ? -1 : 1;
		return memcmp(a->build_id.data, b->build_id.data, a->build_id.size);
	}
	return 0;
}

const struct dso_id dso_id_empty = {
	{
		.maj = 0,
		.min = 0,
		.ino = 0,
		.ino_generation = 0,
	},
	.mmap2_valid = false,
	.mmap2_ino_generation_valid = false,
	{
		.size = 0,
	}
};

bool dso__needs_improve_id(const struct dso *dso, const struct dso_id *id)
{
	const struct dso_id *dso_id = dso__id_const(dso);

	if (!id || build_id__is_defined(&dso_id->build_id))
		return false;

	if (build_id__is_defined(&id->build_id))
		return true;

	return (id->mmap2_valid && !dso_id->mmap2_valid) ||
	       (id->mmap2_ino_generation_valid && !dso_id->mmap2_ino_generation_valid);
}

void __dso__improve_id(struct dso *dso, const struct dso_id *id)
{
	struct dsos *dsos = dso__dsos(dso);
	struct dso_id *dso_id = dso__id(dso);
	bool changed = false;

	/* dsos write lock held by caller. */
	if (!id || build_id__is_defined(&dso_id->build_id))
		return;

	if (build_id__is_defined(&id->build_id)) {
		dso_id->build_id = id->build_id;
		changed = true;
	} else {
		if (id->mmap2_valid && !dso_id->mmap2_valid) {
			dso_id->maj = id->maj;
			dso_id->min = id->min;
			dso_id->ino = id->ino;
			dso_id->mmap2_valid = true;
			changed = true;
		}
		if (id->mmap2_ino_generation_valid && !dso_id->mmap2_ino_generation_valid) {
			dso_id->ino_generation = id->ino_generation;
			dso_id->mmap2_ino_generation_valid = true;
			changed = true;
		}
	}
	if (changed && dsos) {
		/* dsos write lock held by caller. */
		context_unsafe(dsos->sorted = false);
	}
}

int dso_id__cmp(const struct dso_id *a, const struct dso_id *b)
{
	if (!a || !b || a == &dso_id_empty || b == &dso_id_empty) {
		/* There is no valid data to compare so the comparison always returns identical. */
		return 0;
	}

	return __dso_id__cmp(a, b);
}

int dso__cmp_id(struct dso *a, struct dso *b)
{
	return __dso_id__cmp(dso__id(a), dso__id(b));
}

void dso__set_long_name(struct dso *dso, const char *name, bool name_allocated)
{
	dso__set_long_name_id(dso, name, name_allocated);
}

static void __dso__set_short_name(struct dso *dso, const char *name, bool name_allocated)
{
	if (dso__short_name_allocated(dso))
		free((char *)dso__short_name(dso));

	RC_CHK_ACCESS(dso)->short_name		  = name;
	RC_CHK_ACCESS(dso)->short_name_len	  = strlen(name);
	dso__set_short_name_allocated(dso, name_allocated);
}

void dso__set_short_name(struct dso *dso, const char *name, bool name_allocated)
{
	struct dsos *dsos = dso__dsos(dso);

	if (name == NULL)
		return;

	if (dsos) {
		/*
		 * Need to avoid re-sorting the dsos breaking by non-atomically
		 * renaming the dso.
		 */
		down_write(&dsos->lock);
		__dso__set_short_name(dso, name, name_allocated);
		dsos->sorted = false;
		up_write(&dsos->lock);
	} else {
		__dso__set_short_name(dso, name, name_allocated);
	}
}

int dso__name_len(const struct dso *dso)
{
	if (!dso)
		return strlen("[unknown]");
	if (verbose > 0)
		return dso__long_name_len(dso);

	return dso__short_name_len(dso);
}

bool dso__loaded(const struct dso *dso)
{
	return RC_CHK_ACCESS(dso)->loaded;
}

bool dso__sorted_by_name(const struct dso *dso)
{
	struct symbols *symbols = (struct symbols *)&RC_CHK_ACCESS(dso)->symbols;
	bool res;

	down_read(&symbols->lock);
	res = symbols->symbols_by_name != NULL || symbols->cnt == 0;
	up_read(&symbols->lock);
	return res;
}

struct dso *dso__new_id(const char *name, const struct dso_id *id)
{
	RC_STRUCT(dso) *dso = zalloc(sizeof(*dso) + strlen(name) + 1);
	struct dso *res;
	struct dso_data *data;

	if (!dso)
		return NULL;

	if (ADD_RC_CHK(res, dso)) {
		strcpy(dso->name, name);
		if (id)
			dso->id = *id;
		dso__set_long_name_id(res, dso->name, false);
		dso__set_short_name(res, dso->name, false);
		symbols__init(&dso->symbols);
		dso->inlined_nodes = RB_ROOT_CACHED;
		dso->srclines = RB_ROOT_CACHED;
		dso->data_types = RB_ROOT;
		dso->global_vars = RB_ROOT;
		dso->symtab_type = DSO_BINARY_TYPE__NOT_FOUND;
		dso->binary_type = DSO_BINARY_TYPE__NOT_FOUND;
		dso->dbginfo_type = DSO_BINARY_TYPE__NOT_FOUND;
		dso->is_64_bit = (sizeof(void *) == 8);
		dso->loaded = 0;
		dso->rel = 0;
		dso->has_srcline = 1;
		dso->a2l_fails = 1;
		dso->kernel = DSO_SPACE__USER;
		dso->is_kmod = 0;
		dso->needs_swap = DSO_SWAP__UNSET;
		dso->comp = COMP_ID__NONE;
		mutex_init(&dso->lock);
		refcount_set(&dso->refcnt, 1);
		data = &dso->data;
		init_rwsem(&data->lock);
		INIT_LIST_HEAD(&data->open_entry);
		INIT_LIST_HEAD(&data->entries);
	}
	return res;
}

struct dso *dso__new(const char *name)
{
	return dso__new_id(name, NULL);
}

void dso__delete(struct dso *dso)
{
	if (dso__dsos(dso))
		pr_err("DSO %s is still in rbtree when being deleted!\n", dso__long_name(dso));

	/* free inlines first, as they reference symbols */
	inlines__tree_delete(&RC_CHK_ACCESS(dso)->inlined_nodes);
	srcline__tree_delete(&RC_CHK_ACCESS(dso)->srclines);
	symbols__exit(&RC_CHK_ACCESS(dso)->symbols);
	annotated_data_type__tree_delete(dso__data_types(dso));
	global_var_type__tree_delete(dso__global_vars(dso));

	if (RC_CHK_ACCESS(dso)->short_name_allocated) {
		zfree((char **)&RC_CHK_ACCESS(dso)->short_name);
		RC_CHK_ACCESS(dso)->short_name_allocated = false;
	}

	if (RC_CHK_ACCESS(dso)->long_name_allocated) {
		zfree((char **)&RC_CHK_ACCESS(dso)->long_name);
		RC_CHK_ACCESS(dso)->long_name_allocated = false;
	}

	dso__data_close(dso);
	auxtrace_cache__free(RC_CHK_ACCESS(dso)->auxtrace_cache);
	dso_cache__free(dso);
	exit_rwsem(&RC_CHK_ACCESS(dso)->data.lock);
	dso__free_a2l(dso);
	dso__free_a2l_libbfd(dso);
	dso__free_libdw(dso);
	dso__free_symsrc_filename(dso);
	nsinfo__zput(RC_CHK_ACCESS(dso)->nsinfo);
	mutex_destroy(dso__lock(dso));
	RC_CHK_FREE(dso);
}

struct dso *dso__get(struct dso *dso)
{
	struct dso *result;

	if (RC_CHK_GET(result, dso))
		refcount_inc(&RC_CHK_ACCESS(dso)->refcnt);

	return result;
}

void dso__put(struct dso *dso)
{
	if (dso && refcount_dec_and_test(&RC_CHK_ACCESS(dso)->refcnt))
		dso__delete(dso);
	else
		RC_CHK_PUT(dso);
}

int dso__swap_init(struct dso *dso, unsigned char eidata)
{
	enum dso_swap_type type = dso_swap_type__from_elf_data(eidata);

	dso__set_needs_swap(dso, type);
	if (type == DSO_SWAP__UNSET) {
		pr_err("unrecognized DSO data encoding %d\n", eidata);
		return -EINVAL;
	}
	return 0;
}

void dso__set_build_id(struct dso *dso, const struct build_id *bid)
{
	dso__id(dso)->build_id = *bid;
}

bool dso__build_id_equal(const struct dso *dso, const struct build_id *bid)
{
	const struct build_id *dso_bid = dso__bid(dso);

	if (dso_bid->size > bid->size && bid->size > 0 &&
	    dso_bid->size == BUILD_ID_SIZE) {
		/*
		 * For the backward compatibility, it allows a build-id has
		 * trailing zeros.
		 */
		return !memcmp(dso_bid->data, bid->data, bid->size) &&
			!memchr_inv(&dso_bid->data[bid->size], 0,
				    dso_bid->size - bid->size);
	}

	if (bid->size > dso_bid->size && dso_bid->size > 0 &&
	    bid->size == BUILD_ID_SIZE) {
		return !memcmp(dso_bid->data, bid->data, dso_bid->size) &&
			!memchr_inv(&bid->data[dso_bid->size], 0,
				    bid->size - dso_bid->size);
	}

	return dso_bid->size == bid->size &&
	       memcmp(dso_bid->data, bid->data, dso_bid->size) == 0;
}

void dso__read_running_kernel_build_id(struct dso *dso, struct machine *machine)
{
	char path[PATH_MAX];
	struct build_id bid = { .size = 0, };

	if (machine__is_default_guest(machine))
		return;
	snprintf(path, sizeof(path), "%s/sys/kernel/notes", machine->root_dir);
	sysfs__read_build_id(path, &bid);
	dso__set_build_id(dso, &bid);
}

int dso__kernel_module_get_build_id(struct dso *dso,
				    const char *root_dir)
{
	char filename[PATH_MAX];
	struct build_id bid = { .size = 0, };
	/*
	 * kernel module short names are of the form "[module]" and
	 * we need just "module" here.
	 */
	const char *name = dso__short_name(dso) + 1;

	snprintf(filename, sizeof(filename),
		 "%s/sys/module/%.*s/notes/.note.gnu.build-id",
		 root_dir, (int)strlen(name) - 1, name);

	sysfs__read_build_id(filename, &bid);
	dso__set_build_id(dso, &bid);
	return 0;
}

static size_t dso__fprintf_buildid(struct dso *dso, FILE *fp)
{
	char sbuild_id[SBUILD_ID_SIZE];

	build_id__snprintf(dso__bid(dso), sbuild_id, sizeof(sbuild_id));
	return fprintf(fp, "%s", sbuild_id);
}

struct dso__fprintf_cb_args {
	FILE *fp;
	size_t ret;
};

static int dso__fprintf_cb(struct symbol *pos, void *data)
{
	struct dso__fprintf_cb_args *args = data;

	args->ret += symbol__fprintf(pos, args->fp);
	return 0;
}

size_t dso__fprintf(struct dso *dso, FILE *fp)
{
	struct dso__fprintf_cb_args args = {
		.fp = fp,
		.ret = fprintf(fp, "dso: %s (", dso__short_name(dso)),
	};

	if (dso__short_name(dso) != dso__long_name(dso))
		args.ret += fprintf(fp, "%s, ", dso__long_name(dso));
	args.ret += fprintf(fp, "%sloaded, ", dso__loaded(dso) ? "" : "NOT ");
	args.ret += dso__fprintf_buildid(dso, fp);
	args.ret += fprintf(fp, ")\n");
	dso__for_each_symbol(dso, dso__fprintf_cb, &args);

	return args.ret;
}

enum dso_type dso__type(struct dso *dso, struct machine *machine)
{
	int fd = -1;
	enum dso_type type = DSO__TYPE_UNKNOWN;

	if (dso__data_get_fd(dso, machine, dso__find_binary_type(dso), &fd)) {
		type = dso__type_fd(fd);
		dso__data_put_fd(dso);
	}

	return type;
}

int dso__strerror_load(struct dso *dso, char *buf, size_t buflen)
{
	int idx, errnum = *dso__load_errno(dso);
	/*
	 * This must have a same ordering as the enum dso_load_errno.
	 */
	static const char *dso_load__error_str[] = {
	"Internal tools/perf/ library error",
	"Invalid ELF file",
	"Can not read build id",
	"Mismatching build id",
	"Decompression failure",
	};

	BUG_ON(buflen == 0);

	if (errnum >= 0) {
		errno = errnum;
		scnprintf(buf, buflen, "%m");

		return 0;
	}

	if (errnum <  __DSO_LOAD_ERRNO__START || errnum >= __DSO_LOAD_ERRNO__END)
		return -1;

	idx = errnum - __DSO_LOAD_ERRNO__START;
	scnprintf(buf, buflen, "%s", dso_load__error_str[idx]);
	return 0;
}

bool perf_pid_map_tid(const char *dso_name, int *tid)
{
	return sscanf(dso_name, "/tmp/perf-%d.map", tid) == 1;
}

bool is_perf_pid_map_name(const char *dso_name)
{
	int tid;

	return perf_pid_map_tid(dso_name, &tid);
}

struct find_file_offset_data {
	u64 ip;
	u64 offset;
};

/* This will be called for each PHDR in an ELF binary */
static int find_file_offset(u64 start, u64 len, u64 pgoff, void *arg)
{
	struct find_file_offset_data *data = arg;

	if (start <= data->ip && data->ip < start + len) {
		data->offset = pgoff + data->ip - start;
		return 1;
	}
	return 0;
}

static const u8 *__dso__read_symbol(struct dso *dso, const char *symfs_filename,
				    u64 start, size_t len,
				    u8 **out_buf, u64 *out_buf_len, bool *is_64bit)
{
	struct nscookie nsc;
	int fd;
	ssize_t count;
	struct find_file_offset_data data = {
		.ip = start,
	};
	u8 *code_buf = NULL;
	int saved_errno;
	bool nsenter = dso_binary_type__needs_ns(dso__binary_type(dso));

	if (nsenter)
		nsinfo__mountns_enter(dso__nsinfo(dso), &nsc);
	fd = open(symfs_filename, O_RDONLY | O_CLOEXEC);
	saved_errno = errno;
	if (nsenter)
		nsinfo__mountns_exit(&nsc);
	if (fd < 0) {
		errno = saved_errno;
		return NULL;
	}
	if (file__read_maps(fd, /*exe=*/true, find_file_offset, &data, is_64bit) <= 0) {
		close(fd);
		errno = ENOENT;
		return NULL;
	}
	code_buf = malloc(len);
	if (code_buf == NULL) {
		close(fd);
		errno = ENOMEM;
		return NULL;
	}
	count = pread(fd, code_buf, len, data.offset);
	saved_errno = errno;
	close(fd);
	if ((u64)count != len) {
		free(code_buf);
		errno = saved_errno;
		return NULL;
	}
	*out_buf = code_buf;
	*out_buf_len = len;
	return code_buf;
}

/*
 * Read a symbol into memory for disassembly by a library like capstone of
 * libLLVM. If memory is allocated out_buf holds it.
 */
const u8 *dso__read_symbol(struct dso *dso, const char *symfs_filename,
			   const struct map *map, const struct symbol *sym,
			   u8 **out_buf, u64 *out_buf_len, bool *is_64bit)
{
	u64 start = map__rip_2objdump(map, sym->start);
	u64 end = map__rip_2objdump(map, sym->end);
	size_t len = end - start;

	*out_buf = NULL;
	*out_buf_len = 0;
	*is_64bit = false;

	if (dso__binary_type(dso) == DSO_BINARY_TYPE__BPF_IMAGE) {
		/*
		 * Note, there is fallback BPF image disassembly in the objdump
		 * version but it currently does nothing.
		 */
		errno = EOPNOTSUPP;
		return NULL;
	}
	if (dso__binary_type(dso) == DSO_BINARY_TYPE__BPF_PROG_INFO) {
#ifdef HAVE_LIBBPF_SUPPORT
		struct bpf_prog_info_node *info_node;
		struct perf_bpil *info_linear;

		*is_64bit = sizeof(void *) == sizeof(u64);
		info_node = perf_env__find_bpf_prog_info(dso__bpf_prog(dso)->env,
							 dso__bpf_prog(dso)->id);
		if (!info_node) {
			errno = SYMBOL_ANNOTATE_ERRNO__BPF_MISSING_BTF;
			return NULL;
		}
		info_linear = info_node->info_linear;
		if (!(info_linear->arrays & (1UL << PERF_BPIL_JITED_INSNS))) {
			errno = SYMBOL_ANNOTATE_ERRNO__BPF_MISSING_BTF;
			return NULL;
		}
		if (len > info_linear->info.jited_prog_len) {
			pr_debug("BPF symbol length %zu exceeds jited_prog_len %u\n",
				 len, info_linear->info.jited_prog_len);
			errno = SYMBOL_ANNOTATE_ERRNO__BPF_MISSING_BTF;
			return NULL;
		}
		*out_buf_len = len;
		return (const u8 *)(uintptr_t)(info_linear->info.jited_prog_insns);
#else
		pr_debug("No BPF program disassembly support\n");
		errno = EOPNOTSUPP;
		return NULL;
#endif
	}
	return __dso__read_symbol(dso, symfs_filename, start, len,
				  out_buf, out_buf_len, is_64bit);
}

struct debuginfo *dso__debuginfo(struct dso *dso)
{
	struct debuginfo *dinfo;

	mutex_lock(dso__lock(dso));
	dinfo = debuginfo__new(dso);
	mutex_unlock(dso__lock(dso));
	return dinfo;
}

void dso__set_symsrc_filename(struct dso *dso, char *val)
{
	RC_CHK_ACCESS(dso)->symsrc_filename = val;
	dso__free_libdw(dso);
	dso__free_a2l(dso);
	dso__free_a2l_libbfd(dso);
	dso__set_has_srcline(dso, true);
	dso__set_a2l_fails(dso, 0);
}

void dso__find_dbginfo_type(struct dso *dso)
{
	static const enum dso_binary_type dbginfo_types[] = {
		DSO_BINARY_TYPE__FEDORA_DEBUGINFO,
		DSO_BINARY_TYPE__UBUNTU_DEBUGINFO,
		DSO_BINARY_TYPE__MIXEDUP_UBUNTU_DEBUGINFO,
		DSO_BINARY_TYPE__OPENEMBEDDED_DEBUGINFO,
		DSO_BINARY_TYPE__BUILDID_DEBUGINFO,
		DSO_BINARY_TYPE__SYSTEM_PATH_DSO,
		DSO_BINARY_TYPE__DEBUGLINK,
		DSO_BINARY_TYPE__NOT_FOUND,
	};
	const enum dso_binary_type *type;
	struct nscookie nsc;
	char *path;
	bool found, decomp = false, nsenter = false;

	if (dso__dbginfo_type(dso) != DSO_BINARY_TYPE__NOT_FOUND)
		return;

	if (dso__debuginfo_searched(dso))
		return;
	dso__set_debuginfo_searched(dso);

	/* Maybe debug info is in the same file with the symbol table */
	path = __dso__get_filename(dso, "", &decomp, dso__symtab_type(dso),
				   &nsc, &nsenter);
	if (path) {
		found = filename__has_section(path, ".debug_info") ||
			filename__has_section(path, ".zdebug_info");

		dso__put_filename(dso, path, decomp);
		if (nsenter)
			nsinfo__mountns_exit(&nsc);
		if (found) {
			dso__set_dbginfo_type(dso, dso__symtab_type(dso));
			return;
		}
	}

	/* Otherwise check distro debug locations */
	for (type = dbginfo_types; *type != DSO_BINARY_TYPE__NOT_FOUND; type++) {
		path = __dso__get_filename(dso, "", &decomp, *type, &nsc, &nsenter);
		if (path == NULL)
			continue;

		found = filename__has_section(path, ".debug_info") ||
			filename__has_section(path, ".zdebug_info");

		dso__put_filename(dso, path, decomp);
		if (nsenter)
			nsinfo__mountns_exit(&nsc);
		if (found)
			break;
	}

	dso__set_dbginfo_type(dso, *type);
}
