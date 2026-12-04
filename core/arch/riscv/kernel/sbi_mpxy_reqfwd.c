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
 *
 * A request is the registers of the OP-TEE ABI. It comes either as these
 * alone, or as a TEE_CALL message of the RPMI TEE service group: the
 * forwarded RPMI message is then complete, with its header, the call names
 * OP-TEE as its service, and the registers are the service data.
 */

#include <assert.h>
#include <initcall.h>
#include <kernel/boot.h>
#include <kernel/dt.h>
#include <kernel/misc.h>
#include <kernel/panic.h>
#include <kernel/thread_private.h>
#include <libfdt.h>
#include <optee_msg.h>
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

/* RPMI TEE service group */
#define RPMI_SRVGRP_TEE			0x0010

/* TEE_CALL request data, followed by the service data */
struct rpmi_tee_call_req {
	uint32_t sender_id;
	uint32_t target_id;
	uint8_t service[16];
	uint32_t service_data_len;
};

/* TEE_CALL response data, followed by the service response */
struct rpmi_tee_call_resp {
	int32_t status;
	uint32_t service_rsp_len;
};

/* A forwarded TEE_CALL with a request of the OP-TEE ABI */
struct reqfwd_tee_call {
	struct rpmi_message_header hdr;
	struct rpmi_tee_call_req call;
	struct thread_abi_args args;
} __packed;

/* How the current request came, which is how its response goes back */
enum reqfwd_encoding {
	REQFWD_REGISTERS,
	REQFWD_TEE_CALL,
};

/* The UUID of OP-TEE, OPTEE_MSG_UID_0 to OPTEE_MSG_UID_3, as bytes */
static const uint8_t optee_service[16] = {
	OPTEE_MSG_UID_0 >> 24, (OPTEE_MSG_UID_0 >> 16) & 0xff,
	(OPTEE_MSG_UID_0 >> 8) & 0xff, OPTEE_MSG_UID_0 & 0xff,
	OPTEE_MSG_UID_1 >> 24, (OPTEE_MSG_UID_1 >> 16) & 0xff,
	(OPTEE_MSG_UID_1 >> 8) & 0xff, OPTEE_MSG_UID_1 & 0xff,
	OPTEE_MSG_UID_2 >> 24, (OPTEE_MSG_UID_2 >> 16) & 0xff,
	(OPTEE_MSG_UID_2 >> 8) & 0xff, OPTEE_MSG_UID_2 & 0xff,
	OPTEE_MSG_UID_3 >> 24, (OPTEE_MSG_UID_3 >> 16) & 0xff,
	(OPTEE_MSG_UID_3 >> 8) & 0xff, OPTEE_MSG_UID_3 & 0xff,
};

/* The REQUEST_FORWARD channel of a hart */
struct reqfwd_hart {
	uint32_t hart_id;
	uint32_t channel_id;
};

static struct reqfwd_hart reqfwd_harts[CFG_TEE_CORE_NB_CORE] __nex_bss;
static size_t reqfwd_hart_count __nex_bss;
/* How the request a core is handling came, until it is completed */
static enum reqfwd_encoding reqfwd_cur_encoding[CFG_TEE_CORE_NB_CORE]
	__nex_bss;
/* A channel the device tree gives to no hart serves any hart */
static uint32_t reqfwd_any_channel_id __nex_bss;
static bool reqfwd_any_channel __nex_bss;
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
			if (!reqfwd_any_channel) {
				reqfwd_any_channel_id = channel->channel_id;
				reqfwd_any_channel = true;
				DMSG("RPMI reqfwd channel %"PRIu32,
				     channel->channel_id);
			}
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

	if (reqfwd_any_channel)
		return reqfwd_any_channel_id;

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
 * OP-TEE ABI, a0 to a7. A message that is not such a request is completed
 * with an error status and the next one is taken. Called with all
 * exceptions masked.
 */
static enum reqfwd_encoding
reqfwd_retrieve_request(uint32_t channel_id, struct thread_abi_args *args)
{
	union {
		struct thread_abi_args args;
		struct reqfwd_tee_call tee_call;
	} msg = { };
	int32_t status = RPMI_ERR_NOTSUPP;
	size_t len = 0;

	while (true) {
		len = reqfwd_retrieve_message(channel_id, &msg, sizeof(msg));

		if (len == sizeof(msg.args)) {
			*args = msg.args;
			return REQFWD_REGISTERS;
		}

		if (len == sizeof(msg.tee_call) &&
		    msg.tee_call.hdr.servicegroup_id == RPMI_SRVGRP_TEE &&
		    msg.tee_call.call.service_data_len == sizeof(*args) &&
		    !memcmp(msg.tee_call.call.service, optee_service,
			    sizeof(optee_service))) {
			*args = msg.tee_call.args;
			return REQFWD_TEE_CALL;
		}

		EMSG("ReqFwd message of %zu bytes is not a request", len);
		reqfwd_complete_message(channel_id, &status, sizeof(status));
	}
}

/*
 * Complete the current request. Its response is a0 to a4 where the
 * registers came alone, and for a TEE_CALL the service response a1 to a4:
 * a0 says that the call is done, which the completion does there. Called
 * with all exceptions masked.
 */
static void reqfwd_complete_request(uint32_t channel_id,
				    enum reqfwd_encoding encoding,
				    struct thread_abi_args *args)
{
	struct {
		struct rpmi_tee_call_resp resp;
		unsigned long a[4];
	} __packed tee_call = {
		.resp.status = RPMI_SUCCESS,
		.resp.service_rsp_len = sizeof(tee_call.a),
		.a = { args->a1, args->a2, args->a3, args->a4 },
	};

	if (encoding == REQFWD_TEE_CALL)
		reqfwd_complete_message(channel_id, &tee_call,
					sizeof(tee_call));
	else
		reqfwd_complete_message(channel_id, args,
					sizeof(unsigned long) * 5);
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
	enum reqfwd_encoding encoding = REQFWD_REGISTERS;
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
		reqfwd_complete_request(channel_id,
					reqfwd_cur_encoding[get_core_pos()],
					&args);

	while (1) {
		/*
		 * A request that leaves with an RPC is completed by another
		 * call of this function, on this core: it finds here how.
		 */
		encoding = reqfwd_retrieve_request(channel_id, &args);
		reqfwd_cur_encoding[get_core_pos()] = encoding;
		thread_handle_request(&args);
		reqfwd_complete_request(channel_id, encoding, &args);
	}
}
