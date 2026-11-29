#pragma once
/* Sin framework hwrng: solo el tipo, para los drivers que lo llevan en su estructura. */
#include <linux/types.h>
struct hwrng {
	const char *name;
	int (*read)(struct hwrng *rng, void *data, size_t max, bool wait);
	unsigned long priv;
};
