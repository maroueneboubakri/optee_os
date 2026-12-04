// SPDX-License-Identifier: BSD-2-Clause
/*
 * Copyright (c) 2025-2026 NXP
 *
 * RPMI REQUEST_FORWARD service group
 *
 * The requests of the untrusted domain reach OP-TEE as RPMI request
 * messages forwarded by the SBI implementation. OP-TEE takes them from an
 * MPXY channel of the REQUEST_FORWARD service group: it retrieves the
 * current forwarded message, handles it, and completes it with the
 * response data that goes back to the sender.
 */

#include <assert.h>
#include <initcall.h>
#include <kernel/boot.h>
#include <kernel/dt.h>
#include <kernel/misc.h>
#include <kernel/panic.h>
#include <kernel/thread_private.h>
#include <libfdt.h>
#include <riscv.h>
#include <rpmi.h>
#include <sbi.h>
#include <sbi_mpxy.h>
#include <sbi_mpxy_reqfwd.h>
#include <sbi_mpxy_rpmi.h>
#include <stdlib.h>
#include <string.h>
#include <tee/optee_abi.h>
#include <tee/teeabi_opteed.h>
#include <tee/teeabi_opteed_macros.h>
#include <trace.h>
#include <util.h>

/* The REQUEST_FORWARD channel of a hart */
struct reqfwd_hart {
	uint32_t hart_id;
	uint32_t channel_id;
};

static struct reqfwd_hart reqfwd_harts[CFG_TEE_CORE_NB_CORE] __nex_bss;
static size_t reqfwd_hart_count __nex_bss;
/* Response buffer of each core, as large as the MPXY shared memory */
static void *reqfwd_buf[CFG_TEE_CORE_NB_CORE] __nex_bss;
static size_t reqfwd_buf_size __nex_bss;

/*
 * Find the hart a REQUEST_FORWARD channel belongs to: the channel is
 * described by a "riscv,rpmi-mpxy-reqfwd" node in the CPU node of its hart.
 *
 *   cpu0: cpu@0 {
 *       reg = <0x0>;
 *       ...
 *       rpmi_reqfwd_0 {
 *           compatible = "riscv,rpmi-mpxy-reqfwd";
 *           riscv,sbi-mpxy-channel-id = <0x10>;
 *       };
 *   };
 */
static int fdt_get_reqfwd_hartid_by_channel_id(const void *fdt,
					       uint32_t channel_id,
					       uint32_t *hartid)
{
	const char *compat = "riscv,rpmi-mpxy-reqfwd";
	const fdt32_t *val = NULL;
	const fdt32_t *reg = NULL;
	int cpu_offset = 0;
	int offset = 0;
	int len = 0;

	for (offset = fdt_node_offset_by_compatible(fdt, -1, compat);
	     offset >= 0;
	     offset = fdt_node_offset_by_compatible(fdt, offset, compat)) {
		val = fdt_getprop(fdt, offset, "riscv,sbi-mpxy-channel-id",
				  &len);
		if (!val || len < (int)sizeof(fdt32_t) ||
		    fdt32_to_cpu(*val) != channel_id)
			continue;

		cpu_offset = fdt_parent_offset(fdt, offset);
		if (cpu_offset < 0)
			return -1;

		reg = fdt_getprop(fdt, cpu_offset, "reg", &len);
		if (!reg || len < (int)sizeof(fdt32_t))
			return -1;

		*hartid = fdt32_to_cpu(*reg);
		return 0;
	}

	return -1;
}

static TEE_Result reqfwd_init(void)
{
	struct sbi_mpxy_rpmi_channel *channel = NULL;
	const void *fdt = get_external_dt();
	unsigned long shmem_size = 0;
	uint32_t hartid = 0;
	size_t n = 0;

	if (!sbi_mpxy_rpmi_ctx)
		return TEE_SUCCESS;

	if (sbi_mpxy_get_shmem_size(&shmem_size) || !shmem_size)
		return TEE_ERROR_GENERIC;

	for (n = 0; n < CFG_TEE_CORE_NB_CORE; n++) {
		reqfwd_buf[n] = nex_malloc(shmem_size);
		if (!reqfwd_buf[n])
			return TEE_ERROR_OUT_OF_MEMORY;
	}
	reqfwd_buf_size = shmem_size;

	for (n = 0; n < sbi_mpxy_rpmi_ctx->channel_count; n++) {
		channel = &sbi_mpxy_rpmi_ctx->channels[n];
		if (channel->rpmi_attrs.servicegroup_id !=
		    RPMI_SRVGRP_REQUEST_FORWARD)
			continue;

		if (!fdt ||
		    fdt_get_reqfwd_hartid_by_channel_id(fdt,
							channel->channel_id,
							&hartid)) {
			EMSG("No hart for RPMI reqfwd channel %"PRIu32,
			     channel->channel_id);
			continue;
		}

		if (reqfwd_hart_count == ARRAY_SIZE(reqfwd_harts))
			break;

		reqfwd_harts[reqfwd_hart_count].hart_id = hartid;
		reqfwd_harts[reqfwd_hart_count].channel_id =
			channel->channel_id;
		reqfwd_hart_count++;
		DMSG("RPMI reqfwd channel %"PRIu32" serves hart%"PRIu32,
		     channel->channel_id, hartid);
	}

	return TEE_SUCCESS;
}

driver_init(reqfwd_init);

/* The REQUEST_FORWARD channel the calling hart takes its requests from */
static uint32_t reqfwd_channel_id(void)
{
	uint32_t hartid = thread_get_hartid();
	size_t n = 0;

	for (n = 0; n < reqfwd_hart_count; n++)
		if (reqfwd_harts[n].hart_id == hartid)
			return reqfwd_harts[n].channel_id;

	EMSG("No RPMI reqfwd channel for hart%"PRIu32, hartid);
	panic();
}

/*
 * Retrieve the current forwarded message, all of it, into @msg. Returns
 * its length, which may be more than @size: the message is then truncated.
 * Called with all exceptions masked.
 */
static size_t reqfwd_retrieve_message(uint32_t channel_id, void *msg,
				      size_t size)
{
	struct rpmi_reqfwd_retrieve_current_message_resp *resp = NULL;
	struct rpmi_reqfwd_retrieve_current_message_req req = { };
	size_t hdr_size = sizeof(*resp);
	unsigned long ack_len = 0;
	size_t received = 0;
	int rc = 0;

	resp = reqfwd_buf[get_core_pos()];
	if (!resp)
		panic("RPMI reqfwd is not initialized");

	do {
		req.start_index = received;

		rc = sbi_mpxy_send_message_with_response(
			channel_id, RPMI_REQFWD_SRV_RETRIEVE_CURRENT_MESSAGE,
			&req, sizeof(req), resp, reqfwd_buf_size, &ack_len);
		if (rc != SBI_SUCCESS || ack_len < sizeof(resp->status)) {
			EMSG("ReqFwd retrieve failed: rc=%d ack_len=%lu",
			     rc, ack_len);
			panic();
		}

		/* No forwarded message at this time: ask again */
		if (resp->status == RPMI_ERR_NO_DATA && !received)
			continue;

		if (resp->status != RPMI_SUCCESS || ack_len < hdr_size ||
		    resp->returned > ack_len - hdr_size ||
		    (!resp->returned && resp->remaining)) {
			EMSG("ReqFwd retrieve status=%"PRId32, resp->status);
			panic();
		}

		if (received < size)
			memcpy((uint8_t *)msg + received,
			       resp->request_message,
			       MIN(resp->returned, size - received));
		received += resp->returned;
	} while (!received || resp->remaining);

	return received;
}

/* Called with all exceptions masked */
static void reqfwd_complete_message(uint32_t channel_id, void *data,
				    size_t len)
{
	struct rpmi_reqfwd_complete_current_message_resp resp = { };
	unsigned long ack_len = 0;
	int rc = 0;

	rc = sbi_mpxy_send_message_with_response(
		channel_id, RPMI_REQFWD_SRV_COMPLETE_CURRENT_MESSAGE,
		data, len, &resp, sizeof(resp), &ack_len);
	if (rc != SBI_SUCCESS || resp.status != RPMI_SUCCESS)
		panic("SBI ReqFwd complete message returns error");
}

/*
 * Retrieve the next request of the untrusted domain: the registers of the
 * OP-TEE ABI, a0 to a7. Called with all exceptions masked.
 */
static void reqfwd_retrieve_request(uint32_t channel_id,
				    struct thread_abi_args *args)
{
	size_t len = 0;

	len = reqfwd_retrieve_message(channel_id, args, sizeof(*args));
	if (len != sizeof(*args)) {
		EMSG("ReqFwd message of %zu bytes, expected %zu", len,
		     sizeof(*args));
		panic();
	}
}

/*
 * Complete the current request with a0 to a4. Called with all exceptions
 * masked.
 */
static void reqfwd_complete_request(uint32_t channel_id,
				    struct thread_abi_args *args)
{
	reqfwd_complete_message(channel_id, args, sizeof(unsigned long) * 5);
}

#define ABI_ENTRY_TYPE_FAST		1
#define FUNCID_TYPE_SHIFT		31
#define FUNCID_TYPE_MASK		0x1
#define GET_ABI_ENTRY_TYPE(id)		(((id) >> FUNCID_TYPE_SHIFT) & \
					 FUNCID_TYPE_MASK)

static void thread_handle_request(struct thread_abi_args *args)
{
	int rc = 0;

	if (GET_ABI_ENTRY_TYPE(args->a0) == ABI_ENTRY_TYPE_FAST) {
		thread_handle_fast_abi(args);
		args->a5 = args->a4;
		args->a4 = args->a3;
		args->a3 = args->a2;
		args->a2 = args->a1;
		args->a1 = args->a0;
		args->a0 = TEEABI_OPTEED_RETURN_CALL_DONE;
		return;
	}

	rc = thread_handle_std_abi(args->a0, args->a1, args->a2, args->a3,
				   args->a4, args->a5, args->a6, args->a7);
	/*
	 * Normally thread_handle_std_abi() should return via thread_rpc(),
	 * but if thread_handle_std_abi() hasn't switched stack (error
	 * detected) it will do a normal "C" return.
	 */
	args->a1 = rc;
	args->a2 = 0;
	args->a3 = 0;
	args->a4 = 0;
	args->a5 = 0;
	args->a0 = TEEABI_OPTEED_RETURN_CALL_DONE;
}

void __noreturn
thread_return_to_udomain_by_sbi_mpxy(unsigned long arg0,
				     unsigned long arg1,
				     unsigned long arg2,
				     unsigned long arg3,
				     unsigned long arg4,
				     unsigned long arg5 __unused)
{
	struct thread_abi_args args = { .a0 = arg0, .a1 = arg1, .a2 = arg2,
					.a3 = arg3, .a4 = arg4 };
	uint32_t channel_id = 0;

	assert((thread_get_exceptions() & THREAD_EXCP_ALL) == THREAD_EXCP_ALL);

	channel_id = reqfwd_channel_id();

	/*
	 * There is a request to complete unless this hart has just finished
	 * its boot time initialization (TEEABI_OPTEED_RETURN_ENTRY_DONE and
	 * TEEABI_OPTEED_RETURN_ON_DONE).
	 */
	if (arg0 != TEEABI_OPTEED_RETURN_ENTRY_DONE &&
	    arg0 != TEEABI_OPTEED_RETURN_ON_DONE)
		reqfwd_complete_request(channel_id, &args);

	while (1) {
		reqfwd_retrieve_request(channel_id, &args);
		thread_handle_request(&args);
		reqfwd_complete_request(channel_id, &args);
	}
}
