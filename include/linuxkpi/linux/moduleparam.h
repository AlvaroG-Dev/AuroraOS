/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * module_param: cada parametro queda en la seccion __param del modulo
 * (el cargador resuelve __start___param/__stop___param). Hoy solo toman su
 * valor por defecto; la lectura desde la linea de ordenes llegara con K4.
 */
#ifndef _LKPI_LINUX_MODULEPARAM_H
#define _LKPI_LINUX_MODULEPARAM_H

#include <linux/compiler.h>
#include <linux/types.h>
#include <linux/stringify.h>

struct kernel_param;
struct kernel_param_ops {
	unsigned int flags;
	int (*set)(const char *val, const struct kernel_param *kp);
	int (*get)(char *buffer, const struct kernel_param *kp);
	void (*free)(void *arg);
};

struct kernel_param {
	const char *name;
	struct module *mod;
	const struct kernel_param_ops *ops;
	const u16 perm;
	s8 level;
	u8 flags;
	union {
		void *arg;
		const struct kparam_string *str;
		const struct kparam_array *arr;
	};
};

struct kparam_string {
	unsigned int maxlen;
	char *string;
};

struct kparam_array {
	unsigned int max;
	unsigned int elemsize;
	unsigned int *num;
	const struct kernel_param_ops *ops;
	void *elem;
};

#ifndef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX ""
#endif

#define __module_param_call(prefix, name, ops, arg, perm, level, flags) \
	static const char __param_str_##name[] = prefix #name; \
	static struct kernel_param __param_##name __used \
		__section("__param") __aligned(sizeof(void *)) = \
		{ __param_str_##name, NULL, ops, (perm), level, flags, { arg } }

#define module_param_cb_unsafe(name, ops, arg, perm) module_param_cb(name, ops, arg, perm)
#define module_param_cb(name, ops, arg, perm) \
	__module_param_call(MODULE_PARAM_PREFIX, name, ops, arg, perm, -1, 0)
#define module_param_named(name, value, type, perm) \
	__module_param_call(MODULE_PARAM_PREFIX, name, NULL, &(value), perm, -1, 0)
#define module_param(name, type, perm) module_param_named(name, name, type, perm)
#define module_param_named_unsafe(name, value, type, perm) \
	module_param_named(name, value, type, perm)
#define module_param_unsafe(name, type, perm) module_param(name, type, perm)
#define module_param_string(name, string, len, perm) \
	__module_param_call(MODULE_PARAM_PREFIX, name, NULL, string, perm, -1, 0)
#define module_param_array_named(name, array, type, nump, perm) \
	__module_param_call(MODULE_PARAM_PREFIX, name, NULL, array, perm, -1, 0)
#define module_param_array(name, type, nump, perm) \
	module_param_array_named(name, name, type, nump, perm)
#define module_param_call(name, _set, _get, arg, perm) \
	static const struct kernel_param_ops __param_ops_##name = { .set = _set, .get = _get }; \
	module_param_cb(name, &__param_ops_##name, arg, perm)
/* Los parametros solo toman su valor por defecto: set/get utiles para los que los reenvian. */
static inline int param_set_int(const char *val, const struct kernel_param *kp)
{
	long v = 0;
	bool neg = false;

	if (!val || !kp->arg)
		return -22;
	if (*val == '-') {
		neg = true;
		val++;
	}
	if (*val < '0' || *val > '9')
		return -22;
	while (*val >= '0' && *val <= '9')
		v = v * 10 + (*val++ - '0');
	*(int *)kp->arg = (int)(neg ? -v : v);
	return 0;
}
static inline int param_set_charp(const char *val, const struct kernel_param *kp)
{
	*(const char **)kp->arg = val;
	return 0;
}
static inline int param_get_charp(char *buffer, const struct kernel_param *kp)
{
	const char *v = *(const char **)kp->arg;
	int i = 0;

	while (v && v[i] && i < 4094) {
		buffer[i] = v[i];
		i++;
	}
	buffer[i++] = '\n';
	return i;
}
static inline void param_free_charp(void *arg) { }
static inline int param_get_int(char *buffer, const struct kernel_param *kp)
{
	int v = *(int *)kp->arg, n = 0, i = 0;
	unsigned int u = v < 0 ? -(unsigned int)v : (unsigned int)v;
	char tmp[12];

	do {
		tmp[n++] = '0' + u % 10;
		u /= 10;
	} while (u);
	if (v < 0)
		buffer[i++] = '-';
	while (n)
		buffer[i++] = tmp[--n];
	buffer[i++] = '\n';
	buffer[i] = 0;
	return i;
}
#define core_param(name, var, type, perm) module_param_named(name, var, type, perm)

#endif

#ifndef __MODULE_STRING
#include <linux/stringify.h>
#define __MODULE_STRING(x) __stringify(x)
#define kernel_param_lock(mod) do { } while (0)
#define kernel_param_unlock(mod) do { } while (0)
#endif
