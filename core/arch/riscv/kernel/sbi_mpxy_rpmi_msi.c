// SPDX-License-Identifier: BSD-2-Clause
/*
 * Copyright (c) 2025 NXP
 *
 * Notification support for RPMI-over-MPXY channels: MSI plus channel events
 * state, so a channel can be drained on demand instead of polled.
 */

#include <config.h>
#include <kernel/panic.h>
#include <rpmi.h>
#include <sbi_mpxy.h>
#include <sbi_mpxy_rpmi.h>
#include <sbi_mpxy_rpmi_msi.h>
#include <trace.h>
#include <types_ext.h>
#include <util.h>

static void mpxy_mbox_peek_rpmi_data(struct sbi_mpxy_rpmi_channel *mchan,
				     struct sbi_mpxy_notification_data *notif,
				     unsigned long events_data_len)
{
	struct rpmi_notification_event *event = NULL;
	unsigned long pos = 0;
	unsigned long event_size = 0;

	while (pos < events_data_len && !(pos & 0x3) &&
	       events_data_len - pos <= sizeof(*event)) {
		event = (struct rpmi_notification_event *)(void *)
			(notif->events_data + pos);

		event_size = sizeof(*event) + event->event_datalen;
		if (event_size > events_data_len - pos) {
			event_size = events_data_len - pos;
			goto skip_event;
		}
		if (event_size & 0x3)
			goto skip_event;

		/*
		 * TODO: hand the event to whoever registered interest in this
		 * channel. There is no such registration yet, so for now
		 * events are only accounted for.
		 */
		DMSG("MPXY channel 0x%" PRIx32 ": event 0x%" PRIx32 " len %u",
		     mchan->channel_id, event->event_id, event->event_datalen);

skip_event:
		pos += event_size;
	}
}

static int mpxy_mbox_setup_events(struct sbi_mpxy_rpmi_channel *mchan)
{
	int rc = 0;

	/* Do nothing if events state is not supported */
	if (!mchan->have_events_state)
		return 0;

	/* Fail if events state is already enabled */
	if (mchan->attrs.events_state_ctrl)
		return RPMI_ERR_ALREADY;

	mchan->attrs.events_state_ctrl = 1;
	rc = sbi_mpxy_write_attributes(mchan->channel_id,
				       SBI_MPXY_ATTR_EVENTS_STATE_CONTROL, 1,
				       &mchan->attrs.events_state_ctrl);
	if (rc) {
		EMSG("Enable events state failed for MPXY channel 0x%" PRIx32,
		     mchan->channel_id);
		mchan->attrs.events_state_ctrl = 0;
		return rc;
	}

	return 0;
}

static void mpxy_mbox_cleanup_events(struct sbi_mpxy_rpmi_channel *mchan)
{
	int rc = 0;

	if (!mchan->have_events_state)
		return;

	if (!mchan->attrs.events_state_ctrl)
		return;

	mchan->attrs.events_state_ctrl = 0;
	rc = sbi_mpxy_write_attributes(mchan->channel_id,
				       SBI_MPXY_ATTR_EVENTS_STATE_CONTROL, 1,
				       &mchan->attrs.events_state_ctrl);
	if (rc)
		EMSG("Disable events state failed for MPXY channel 0x%" PRIx32,
		     mchan->channel_id);
}

static int mpxy_mbox_setup_msi(struct sbi_mpxy_rpmi_channel *mchan)
{
	if (!IS_ENABLED(CFG_RISCV_APLIC_MSI) || !IS_ENABLED(CFG_RISCV_IMSIC))
		return 0;

	/* Do nothing if this channel has no MSI */
	if (mchan->msi_irq == UINT32_MAX)
		return 0;

	/* Fail if MSI is already enabled */
	if (mchan->attrs.msi_control)
		return RPMI_ERR_ALREADY;

	/*
	 * TODO: register the channel MSI handler, then enable MSI control by
	 * writing SBI_MPXY_ATTR_MSI_CONTROL.
	 *
	 * The handler is to be registered with interrupt_add_handler()
	 * from <kernel/interrupt.h>, with a struct itr_handler bound to the
	 * IMSIC interrupt chip. That is not there yet, so refuse rather
	 * than enable MSI in the firmware with no handler attached on this
	 * side.
	 */
	EMSG("MPXY channel 0x%" PRIx32 ": MSI handler not implemented",
	     mchan->channel_id);

	return RPMI_ERR_NOTSUPP;
}

static void mpxy_mbox_cleanup_msi(struct sbi_mpxy_rpmi_channel *mchan)
{
	int rc = 0;

	if (!IS_ENABLED(CFG_RISCV_APLIC_MSI) || !IS_ENABLED(CFG_RISCV_IMSIC))
		return;

	if (mchan->msi_irq == UINT32_MAX)
		return;

	if (!mchan->attrs.msi_control)
		return;

	mchan->attrs.msi_control = 0;
	rc = sbi_mpxy_write_attributes(mchan->channel_id,
				       SBI_MPXY_ATTR_MSI_CONTROL, 1,
				       &mchan->attrs.msi_control);
	if (rc)
		EMSG("Disable MSI control failed for MPXY channel 0x%" PRIx32,
		     mchan->channel_id);

	/* TODO: free the channel MSI handler once one is registered */
}

bool sbi_mpxy_rpmi_msi_peek_data(struct sbi_mpxy_rpmi_channel *mchan)
{
	struct sbi_mpxy_notification_data *notif = mchan->notif;
	bool have_notifications = false;
	unsigned long data_len = 0;
	int rc = 0;

	if (!(mchan->attrs.capability & SBI_MPXY_CHAN_CAP_GET_NOTIFICATIONS))
		return false;

	while (true) {
		rc = sbi_mpxy_get_notification_events(mchan->channel_id, notif,
						      &data_len);
		if (rc || !data_len)
			break;

		if (mchan->attrs.msg_proto_id == SBI_MPXY_MSGPROTO_RPMI_ID)
			mpxy_mbox_peek_rpmi_data(mchan, notif, data_len);

		have_notifications = true;
	}

	return have_notifications;
}

int sbi_mpxy_rpmi_msi_startup(struct sbi_mpxy_rpmi_channel *mchan)
{
	int rc = 0;

	if (mchan->started)
		return RPMI_ERR_ALREADY;

	rc = mpxy_mbox_setup_msi(mchan);
	if (rc)
		return rc;

	rc = mpxy_mbox_setup_events(mchan);
	if (rc) {
		mpxy_mbox_cleanup_msi(mchan);
		return rc;
	}

	mchan->started = true;

	return 0;
}

void sbi_mpxy_rpmi_msi_shutdown(struct sbi_mpxy_rpmi_channel *mchan)
{
	if (!mchan->started)
		return;

	mchan->started = false;

	mpxy_mbox_cleanup_events(mchan);
	mpxy_mbox_cleanup_msi(mchan);
}
