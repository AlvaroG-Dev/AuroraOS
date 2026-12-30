/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Bus I2C simulado para probar los drivers en QEMU: solo existe si un SSDT de pruebas declara el
 * controlador "AURF0001" (tests/audio/amp-ssdt.asl). Detras hay una memoria de registros de 32 bits
 * (CS35L41) por cada direccion, con lo minimo para que el chip parezca recien encendido.
 */
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include "amps.h"

#define NREG 4096
static struct { u32 reg, val; u16 addr; bool used; } *mem;
static unsigned long nwr, nrd;

static u32 *reg_at(u16 addr, u32 reg, bool create)
{
	unsigned int h = (reg / 4 * 2654435761u ^ addr * 40503u) % NREG, i;

	for (i = 0; i < NREG; i++, h = (h + 1) % NREG) {
		if (mem[h].used && mem[h].reg == reg && mem[h].addr == addr)
			return &mem[h].val;
		if (!mem[h].used) {
			if (!create)
				return NULL;
			mem[h].used = true;
			mem[h].reg = reg;
			mem[h].addr = addr;
			return &mem[h].val;
		}
	}
	return NULL;
}

static u32 rd(u16 addr, u32 reg)
{
	u32 *p;

	switch (reg) {
	case 0x00000000: return 0x00035A40;	/* CS35L41_DEVID */
	case 0x00000004: return 0x000000B2;	/* REVID */
	case 0x00000010: return 0x00000008;	/* OTPID */
	case 0x0001001C: return 0x00000002;	/* IRQ1_STATUS4: OTP_BOOT_DONE */
	case 0x00010010: return 0x01000000 | 0x00800000;	/* IRQ1_STATUS1: PUP/PDN hechos */
	}
	p = reg_at(addr, reg, false);
	return p ? *p : 0;
}

static int fake_xfer(struct i2c_adapter *adap, struct i2c_msg *m, int num)
{
	static u32 cur;
	int i, j;

	for (i = 0; i < num; i++) {
		if (m[i].flags & I2C_M_RD) {
			for (j = 0; j + 4 <= m[i].len; j += 4, cur += 4)
				put_unaligned_be32(rd(m[i].addr, cur), m[i].buf + j);
			nrd++;
			continue;
		}
		if (m[i].len < 4)
			continue;
		cur = get_unaligned_be32(m[i].buf);
		for (j = 4; j + 4 <= m[i].len; j += 4, cur += 4) {
			u32 *p = reg_at(m[i].addr, cur, true);

			if (p)
				*p = get_unaligned_be32(m[i].buf + j);
			nwr++;
		}
	}
	return num;
}

static u32 fake_func(struct i2c_adapter *adap) { return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL; }

static const struct i2c_algorithm fake_algo = { .master_xfer = fake_xfer, .functionality = fake_func };
static struct i2c_adapter fake = { .owner = THIS_MODULE, .algo = &fake_algo, .name = "I2C simulado", .nr = -1 };

struct i2c_adapter *amps_fake_i2c(const char *hid)
{
	int r;

	if (strcmp(hid, "AURF0001"))
		return NULL;
	mem = kvcalloc(NREG, sizeof(*mem), GFP_KERNEL);
	if (!mem)
		return ERR_PTR(-ENOMEM);
	pr_warn("amplificadores: bus I2C SIMULADO (SSDT de pruebas)\n");
	r = i2c_add_adapter(&fake);
	return r ? ERR_PTR(r) : &fake;
}
