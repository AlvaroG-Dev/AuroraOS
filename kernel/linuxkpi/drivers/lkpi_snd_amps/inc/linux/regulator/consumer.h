/* SPDX-License-Identifier: GPL-2.0-only */
/* Sin reguladores: en un PC las alimentaciones del amplificador las da la placa. */
#ifndef _LKPI_AMPS_REGULATOR_H
#define _LKPI_AMPS_REGULATOR_H
struct regulator;
struct device;
struct regulator_bulk_data {
	const char *supply;
	struct regulator *consumer;
};
static inline int devm_regulator_bulk_get(struct device *dev, int n, struct regulator_bulk_data *r) { return 0; }
static inline int regulator_bulk_enable(int n, struct regulator_bulk_data *r) { return 0; }
static inline int regulator_bulk_disable(int n, struct regulator_bulk_data *r) { return 0; }
#endif
