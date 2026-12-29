/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LINUX_KHO_INTERNAL_H
#define LINUX_KHO_INTERNAL_H

#include <linux/kexec_handover.h>
#include <linux/list.h>
#include <linux/types.h>

#ifdef CONFIG_KEXEC_HANDOVER_DEBUGFS
#include <linux/debugfs.h>

struct kho_debugfs {
	struct dentry *dir;
	struct dentry *sub_fdt_dir;
	struct list_head fdt_list;
};

#else
struct kho_debugfs {};
#endif

extern struct kho_bootmem *kho_bootmem;
extern unsigned int kho_bootmem_cnt;

enum kho_incoming_state {
	KHO_INCOMING_NONE,
	KHO_INCOMING_REVIVED,
	KHO_INCOMING_FAILED,
};

enum kho_incoming_state kho_in_state(void);
unsigned long kho_in_preserved_size(void);
unsigned long kho_in_restored_size(void);

#ifdef CONFIG_KEXEC_HANDOVER_DEBUGFS
void kho_debugfs_init(void);
void kho_in_debugfs_init(struct kho_debugfs *dbg, const void *fdt);
void kho_out_debugfs_init(struct kho_debugfs *dbg);
int kho_debugfs_blob_add(struct kho_debugfs *dbg, const char *name,
			 const void *blob, size_t size, bool root);
void kho_debugfs_blob_remove(struct kho_debugfs *dbg, void *blob);
#else
static inline void kho_debugfs_init(void) { }
static inline void kho_in_debugfs_init(struct kho_debugfs *dbg,
				       const void *fdt) { }
static inline void kho_out_debugfs_init(struct kho_debugfs *dbg) { }
static inline int kho_debugfs_blob_add(struct kho_debugfs *dbg,
				       const char *name, const void *blob,
				       size_t size, bool root) { return 0; }
static inline void kho_debugfs_blob_remove(struct kho_debugfs *dbg,
					   void *blob) { }
#endif /* CONFIG_KEXEC_HANDOVER_DEBUGFS */

#ifdef CONFIG_SYSFS
int kho_sysfs_init(void);
#else
static inline int kho_sysfs_init(void) { return 0; }
#endif

#endif /* LINUX_KHO_INTERNAL_H */
