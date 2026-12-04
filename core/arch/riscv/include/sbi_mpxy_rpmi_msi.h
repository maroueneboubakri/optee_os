/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Copyright (c) 2025 NXP
 *
 * Notification support for RPMI-over-MPXY channels.
 *
 * The reqfwd transport in sbi_mpxy_reqfwd.c polls the channel. Where the
 * firmware supports it, a channel can instead raise an MSI and keep an
 * events state, so OP-TEE only drains the channel when there is something
 * to drain. This header covers that optional layer.
 */

#ifndef __SBI_MPXY_RPMI_MSI_H
#define __SBI_MPXY_RPMI_MSI_H

#if defined(CFG_RISCV_SBI_MPXY_RPMI_MSI)

#include <sbi_mpxy_rpmi.h>
#include <types_ext.h>

/*
 * sbi_mpxy_rpmi_msi_startup() - Enable MSI and events state on a channel
 * @mchan: channel to start
 *
 * Return: 0 on success, negative RPMI error code otherwise.
 */
int sbi_mpxy_rpmi_msi_startup(struct sbi_mpxy_rpmi_channel *mchan);

/*
 * sbi_mpxy_rpmi_msi_shutdown() - Undo sbi_mpxy_rpmi_msi_startup()
 * @mchan: channel to stop
 */
void sbi_mpxy_rpmi_msi_shutdown(struct sbi_mpxy_rpmi_channel *mchan);

/*
 * sbi_mpxy_rpmi_msi_peek_data() - Drain pending notification events
 * @mchan: channel to drain
 *
 * Return: true if at least one event was retrieved.
 */
bool sbi_mpxy_rpmi_msi_peek_data(struct sbi_mpxy_rpmi_channel *mchan);

#endif /*defined(CFG_RISCV_SBI_MPXY_RPMI_MSI)*/
#endif /*__SBI_MPXY_RPMI_MSI_H*/
