/* SPDX-License-Identifier: GPL-2.0+ */
#ifndef __XARRAY_SHARED_H__
#define __XARRAY_SHARED_H__

#define XA_DEBUG
#include "shared.h"

struct xarray;
extern struct xarray *xa_check_unlinked;
extern unsigned int xa_linked_frees;

#endif /* __XARRAY_SHARED_H__ */
