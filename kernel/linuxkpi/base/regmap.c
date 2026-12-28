// SPDX-License-Identifier: GPL-2.0-only
/*
 * regmap minimo (ver linux/regmap.h): mapas por funciones con cache en una tabla
 * dispersa. Sirve a sound/hda/core/regmap.c (los verbos HDA como pseudo-registros).
 * La cache solo se llena con escrituras (como regcache de Linux sin valores por
 * omision), asi regcache_reg_cached() significa "ya se escribio".
 */
#include <linux/kernel.h>
#include <linux/export.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/string.h>

struct lkpi_rm_ent {
	unsigned int reg, val;
	bool dirty;
};

struct regmap {
	struct device *dev;
	void *ctx;
	struct regmap_config cfg;
	struct mutex lock;
	struct lkpi_rm_ent *ents;	/* tabla ordenada por reg */
	unsigned int n, cap;
	bool cache_only, bypass;
};

struct regmap *lkpi_regmap_init(struct device *dev, const struct regmap_bus *bus, void *ctx,
				const struct regmap_config *cfg)
{
	struct regmap *m;

	if (bus || !cfg || !cfg->reg_read || !cfg->reg_write)
		return ERR_PTR(-EOPNOTSUPP);
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return ERR_PTR(-ENOMEM);
	m->dev = dev;
	m->ctx = ctx;
	m->cfg = *cfg;
	mutex_init(&m->lock);
	return m;
}
EXPORT_SYMBOL(lkpi_regmap_init);

void regmap_exit(struct regmap *m)
{
	if (IS_ERR_OR_NULL(m))
		return;
	kfree(m->ents);
	kfree(m);
}
EXPORT_SYMBOL(regmap_exit);

static void rm_lock(struct regmap *m)
{
	if (!m->cfg.disable_locking)
		mutex_lock(&m->lock);
}

static void rm_unlock(struct regmap *m)
{
	if (!m->cfg.disable_locking)
		mutex_unlock(&m->lock);
}

static bool rm_cached(const struct regmap *m)
{
	return m->cfg.cache_type != REGCACHE_NONE;
}

static bool rm_volatile(struct regmap *m, unsigned int reg)
{
	return m->cfg.volatile_reg && m->cfg.volatile_reg(m->dev, reg);
}

static struct lkpi_rm_ent *rm_find(struct regmap *m, unsigned int reg, unsigned int *pos)
{
	unsigned int lo = 0, hi = m->n;

	while (lo < hi) {
		unsigned int mid = (lo + hi) / 2;

		if (m->ents[mid].reg == reg) {
			if (pos)
				*pos = mid;
			return &m->ents[mid];
		}
		if (m->ents[mid].reg < reg)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (pos)
		*pos = lo;
	return NULL;
}

static int rm_store(struct regmap *m, unsigned int reg, unsigned int val, bool dirty)
{
	unsigned int pos;
	struct lkpi_rm_ent *e = rm_find(m, reg, &pos);

	if (e) {
		e->val = val;
		e->dirty = dirty;
		return 0;
	}
	if (m->n == m->cap) {
		unsigned int ncap = m->cap ? m->cap * 2 : 64;
		struct lkpi_rm_ent *ne = krealloc(m->ents, ncap * sizeof(*ne), GFP_KERNEL);

		if (!ne)
			return -ENOMEM;
		m->ents = ne;
		m->cap = ncap;
	}
	memmove(&m->ents[pos + 1], &m->ents[pos], (m->n - pos) * sizeof(*m->ents));
	m->ents[pos].reg = reg;
	m->ents[pos].val = val;
	m->ents[pos].dirty = dirty;
	m->n++;
	return 0;
}

static int rm_read(struct regmap *m, unsigned int reg, unsigned int *val)
{
	struct lkpi_rm_ent *e;

	if (m->cfg.readable_reg && !m->cfg.readable_reg(m->dev, reg))
		return -EIO;
	if (rm_cached(m) && !m->bypass && !rm_volatile(m, reg)) {
		e = rm_find(m, reg, NULL);
		if (e) {
			*val = e->val;
			return 0;
		}
	}
	if (m->cache_only)
		return -EBUSY;
	return m->cfg.reg_read(m->ctx, reg, val);
}

static int rm_write(struct regmap *m, unsigned int reg, unsigned int val)
{
	int rc;

	if (m->cfg.writeable_reg && !m->cfg.writeable_reg(m->dev, reg))
		return -EIO;
	if (m->cache_only && rm_cached(m) && !rm_volatile(m, reg))
		return rm_store(m, reg, val, true);
	rc = m->cfg.reg_write(m->ctx, reg, val);
	if (!rc && rm_cached(m) && !m->bypass && !rm_volatile(m, reg))
		rc = rm_store(m, reg, val, false);
	return rc;
}

int regmap_read(struct regmap *m, unsigned int reg, unsigned int *val)
{
	int rc;

	rm_lock(m);
	rc = rm_read(m, reg, val);
	rm_unlock(m);
	return rc;
}
EXPORT_SYMBOL(regmap_read);

int regmap_write(struct regmap *m, unsigned int reg, unsigned int val)
{
	int rc;

	rm_lock(m);
	rc = rm_write(m, reg, val);
	rm_unlock(m);
	return rc;
}
EXPORT_SYMBOL(regmap_write);

int regmap_update_bits_base(struct regmap *m, unsigned int reg, unsigned int mask, unsigned int val,
			    bool *change, bool async, bool force)
{
	unsigned int orig, tmp;
	int rc;

	rm_lock(m);
	rc = rm_read(m, reg, &orig);
	if (rc)
		goto out;
	tmp = (orig & ~mask) | (val & mask);
	if (change)
		*change = tmp != orig;
	if (force || tmp != orig)
		rc = rm_write(m, reg, tmp);
out:
	rm_unlock(m);
	return rc;
}
EXPORT_SYMBOL(regmap_update_bits_base);

bool regcache_reg_cached(struct regmap *m, unsigned int reg)
{
	bool r;

	rm_lock(m);
	r = rm_find(m, reg, NULL) != NULL;
	rm_unlock(m);
	return r;
}
EXPORT_SYMBOL(regcache_reg_cached);

int regcache_sync(struct regmap *m)
{
	unsigned int i;
	int rc = 0;

	rm_lock(m);
	for (i = 0; i < m->n; i++) {
		if (!m->ents[i].dirty)
			continue;
		if (m->cfg.writeable_reg && !m->cfg.writeable_reg(m->dev, m->ents[i].reg))
			continue;
		rc = m->cfg.reg_write(m->ctx, m->ents[i].reg, m->ents[i].val);
		if (rc)
			break;
		m->ents[i].dirty = false;
	}
	rm_unlock(m);
	return rc;
}
EXPORT_SYMBOL(regcache_sync);

void regcache_mark_dirty(struct regmap *m)
{
	unsigned int i;

	rm_lock(m);
	for (i = 0; i < m->n; i++)
		m->ents[i].dirty = true;
	rm_unlock(m);
}
EXPORT_SYMBOL(regcache_mark_dirty);

void regcache_cache_only(struct regmap *m, bool enable)
{
	rm_lock(m);
	m->cache_only = enable;
	rm_unlock(m);
}
EXPORT_SYMBOL(regcache_cache_only);

void regcache_cache_bypass(struct regmap *m, bool enable)
{
	rm_lock(m);
	m->bypass = enable;
	rm_unlock(m);
}
EXPORT_SYMBOL(regcache_cache_bypass);
