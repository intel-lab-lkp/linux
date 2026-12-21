// SPDX-License-Identifier: GPL-2.0

#include <linux/iio/iio.h>

#if IS_ENABLED(CONFIG_IIO)

__rust_helper void *rust_helper_iio_priv(const struct iio_dev *indio_dev)
{
	return iio_priv(indio_dev);
}

#endif
