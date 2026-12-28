// SPDX-License-Identifier: GPL-2.0-only
/*
 * Framework de componentes (linux/component.h), version reducida de
 * drivers/base/component.c: componentes (component_add), agregados
 * (component_master_add_with_match), emparejamiento por compare/compare_typed y
 * bind/unbind en orden. Sin debugfs, sin aggregate_device nuevo ni release de
 * emparejamientos: los driver de la capa solo necesitan el HDA <-> i915.
 */
#include <linux/kernel.h>
#include <linux/export.h>
#include <linux/component.h>
#include <linux/device.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>

struct component_match_array {
	void *data;
	int (*compare)(struct device *, void *);
	int (*compare_typed)(struct device *, int, void *);
	void (*release)(struct device *, void *);
	struct component *component;
	bool duplicate;
};

struct component_match {
	size_t alloc;
	size_t num;
	struct component_match_array *compare;
};

struct master {
	struct list_head node;
	bool bound;
	const struct component_master_ops *ops;
	struct device *parent;
	struct component_match *match;
};

struct component {
	struct list_head node;
	struct master *master;
	bool bound;
	const struct component_ops *ops;
	int subcomponent;
	struct device *dev;
};

static DEFINE_MUTEX(component_mutex);
static LIST_HEAD(component_list);
static LIST_HEAD(masters);

static struct master *__master_find(struct device *parent, const struct component_master_ops *ops)
{
	struct master *m;

	list_for_each_entry(m, &masters, node)
		if (m->parent == parent && (!ops || m->ops == ops))
			return m;
	return NULL;
}

static struct component *find_component(struct master *master, struct component_match_array *mc)
{
	struct component *c;

	list_for_each_entry(c, &component_list, node) {
		if (c->master && c->master != master)
			continue;
		if (mc->compare && mc->compare(c->dev, mc->data))
			return c;
		if (mc->compare_typed && mc->compare_typed(c->dev, c->subcomponent, mc->data))
			return c;
	}
	return NULL;
}

static int find_components(struct master *master)
{
	struct component_match *match = master->match;
	size_t i;

	for (i = 0; i < match->num; i++) {
		struct component_match_array *mc = &match->compare[i];
		struct component *c;

		if (mc->component)
			continue;
		c = find_component(master, mc);
		if (!c)
			return 0;
		mc->component = c;
		c->master = master;
	}
	return 1;
}

static void remove_component(struct master *master, struct component *c)
{
	size_t i;

	for (i = 0; master->match && i < master->match->num; i++)
		if (master->match->compare[i].component == c)
			master->match->compare[i].component = NULL;
	c->master = NULL;
}

static void master_unbind(struct master *master)
{
	if (master->bound && master->ops->unbind)
		master->ops->unbind(master->parent);
	master->bound = false;
}

static void take_down_master(struct master *master)
{
	size_t i;

	master_unbind(master);
	for (i = 0; master->match && i < master->match->num; i++) {
		struct component *c = master->match->compare[i].component;

		if (c) {
			c->master = NULL;
			master->match->compare[i].component = NULL;
		}
	}
}

static int try_to_bring_up_master(struct master *master)
{
	int ret;

	if (master->bound)
		return 0;
	if (!find_components(master))
		return 0;
	ret = master->ops->bind(master->parent);
	if (ret < 0)
		return ret;
	master->bound = true;
	return 1;
}

static void try_to_bring_up_masters(struct master *aggregate)
{
	struct master *m;

	list_for_each_entry(m, &masters, node) {
		if (aggregate && m != aggregate)
			continue;
		try_to_bring_up_master(m);
	}
}

int component_master_add_with_match(struct device *parent, const struct component_master_ops *ops,
				    struct component_match *match)
{
	struct master *master;
	int ret;

	if (!match)
		return -EINVAL;
	master = kzalloc(sizeof(*master), GFP_KERNEL);
	if (!master)
		return -ENOMEM;
	master->parent = parent;
	master->ops = ops;
	master->match = match;
	mutex_lock(&component_mutex);
	list_add(&master->node, &masters);
	ret = try_to_bring_up_master(master);
	if (ret < 0) {
		list_del(&master->node);
		kfree(master);
	} else {
		ret = 0;
	}
	mutex_unlock(&component_mutex);
	return ret;
}
EXPORT_SYMBOL(component_master_add_with_match);

void component_master_del(struct device *parent, const struct component_master_ops *ops)
{
	struct master *master;

	mutex_lock(&component_mutex);
	master = __master_find(parent, ops);
	if (master) {
		take_down_master(master);
		list_del(&master->node);
		kfree(master->match ? master->match->compare : NULL);
		kfree(master->match);
		kfree(master);
	}
	mutex_unlock(&component_mutex);
}
EXPORT_SYMBOL(component_master_del);

bool component_master_is_bound(struct device *parent, const struct component_master_ops *ops)
{
	struct master *m;
	bool r = false;

	mutex_lock(&component_mutex);
	m = __master_find(parent, ops);
	if (m)
		r = m->bound;
	mutex_unlock(&component_mutex);
	return r;
}
EXPORT_SYMBOL(component_master_is_bound);

static void component_match_add_array(struct device *parent, struct component_match **matchptr,
				      void (*release)(struct device *, void *),
				      int (*compare)(struct device *, void *),
				      int (*compare_typed)(struct device *, int, void *), void *data)
{
	struct component_match *match = *matchptr;
	struct component_match_array *a;

	if (IS_ERR(match))
		return;
	if (!match) {
		match = kzalloc(sizeof(*match), GFP_KERNEL);
		if (!match) {
			*matchptr = ERR_PTR(-ENOMEM);
			return;
		}
		*matchptr = match;
	}
	if (match->num == match->alloc) {
		size_t n = match->alloc ? match->alloc * 2 : 4;
		struct component_match_array *na = krealloc(match->compare, n * sizeof(*na), GFP_KERNEL);

		if (!na) {
			*matchptr = ERR_PTR(-ENOMEM);
			return;
		}
		match->compare = na;
		match->alloc = n;
	}
	a = &match->compare[match->num++];
	memset(a, 0, sizeof(*a));
	a->compare = compare;
	a->compare_typed = compare_typed;
	a->release = release;
	a->data = data;
}

void component_match_add_release(struct device *parent, struct component_match **matchptr,
				 void (*release)(struct device *, void *),
				 int (*compare)(struct device *, void *), void *compare_data)
{
	component_match_add_array(parent, matchptr, release, compare, NULL, compare_data);
}
EXPORT_SYMBOL(component_match_add_release);

void component_match_add_typed(struct device *parent, struct component_match **matchptr,
			       int (*compare_typed)(struct device *, int, void *), void *compare_data)
{
	component_match_add_array(parent, matchptr, NULL, NULL, compare_typed, compare_data);
}
EXPORT_SYMBOL(component_match_add_typed);

int component_compare_dev(struct device *dev, void *data)
{
	return dev == data;
}
EXPORT_SYMBOL_GPL(component_compare_dev);

int component_compare_dev_name(struct device *dev, void *data)
{
	return !strcmp(dev_name(dev), data);
}
EXPORT_SYMBOL_GPL(component_compare_dev_name);

int component_bind_all(struct device *parent, void *data)
{
	struct master *master;
	struct component *c;
	size_t i;
	int ret = 0;

	/* Se llama desde ops->bind del agregado, con component_mutex ya tomado. */
	master = __master_find(parent, NULL);
	if (!master)
		return -EINVAL;
	for (i = 0; i < master->match->num; i++) {
		c = master->match->compare[i].component;
		if (!c)
			continue;
		if (c->ops && c->ops->bind) {
			ret = c->ops->bind(c->dev, master->parent, data);
			if (ret < 0)
				goto err;
		}
		c->bound = true;
	}
	return 0;
err:
	while (i--) {
		c = master->match->compare[i].component;
		if (c && c->bound) {
			if (c->ops && c->ops->unbind)
				c->ops->unbind(c->dev, master->parent, data);
			c->bound = false;
		}
	}
	return ret;
}
EXPORT_SYMBOL_GPL(component_bind_all);

void component_unbind_all(struct device *parent, void *data)
{
	struct master *master;
	size_t i;

	master = __master_find(parent, NULL);
	if (!master)
		return;
	for (i = master->match->num; i--;) {
		struct component *c = master->match->compare[i].component;

		if (c && c->bound) {
			if (c->ops && c->ops->unbind)
				c->ops->unbind(c->dev, master->parent, data);
			c->bound = false;
		}
	}
}
EXPORT_SYMBOL_GPL(component_unbind_all);

int component_add_typed(struct device *dev, const struct component_ops *ops, int subcomponent)
{
	struct component *c = kzalloc(sizeof(*c), GFP_KERNEL);

	if (!c)
		return -ENOMEM;
	c->ops = ops;
	c->dev = dev;
	c->subcomponent = subcomponent;
	mutex_lock(&component_mutex);
	list_add_tail(&c->node, &component_list);
	try_to_bring_up_masters(NULL);
	mutex_unlock(&component_mutex);
	return 0;
}
EXPORT_SYMBOL_GPL(component_add_typed);

int component_add(struct device *dev, const struct component_ops *ops)
{
	return component_add_typed(dev, ops, 0);
}
EXPORT_SYMBOL_GPL(component_add);

void component_del(struct device *dev, const struct component_ops *ops)
{
	struct component *c, *found = NULL;

	mutex_lock(&component_mutex);
	list_for_each_entry(c, &component_list, node)
		if (c->dev == dev && c->ops == ops) {
			list_del(&c->node);
			found = c;
			break;
		}
	if (found) {
		if (found->master)
			take_down_master(found->master);
		kfree(found);
		try_to_bring_up_masters(NULL);
	}
	mutex_unlock(&component_mutex);
}
EXPORT_SYMBOL_GPL(component_del);
