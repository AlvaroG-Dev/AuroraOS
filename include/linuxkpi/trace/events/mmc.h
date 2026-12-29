/* SPDX-License-Identifier: GPL-2.0-only */
/* Puntos de traza del nucleo MMC: sin trazado en la capa. */
#ifndef _LKPI_TRACE_EVENTS_MMC_H
#define _LKPI_TRACE_EVENTS_MMC_H
#define trace_mmc_request_start(h, m) do { (void)(h); (void)(m); } while (0)
#define trace_mmc_request_done(h, m) do { (void)(h); (void)(m); } while (0)
#endif
