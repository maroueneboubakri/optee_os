/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Copyright (c) 2025-2026 NXP
 *
 * RPMI REQUEST_FORWARD service group
 */

#ifndef __SBI_MPXY_REQFWD_H
#define __SBI_MPXY_REQFWD_H

#if defined(CFG_RISCV_SBI_MPXY_RPMI_REQFWD)

#ifndef __ASSEMBLER__

#include <compiler.h>
#include <stdint.h>

/* RPMI REQUEST_FORWARD service group service IDs */
enum rpmi_reqfwd_service_id {
	RPMI_REQFWD_SRV_ENABLE_NOTIFICATION = 0x01,
	RPMI_REQFWD_SRV_RETRIEVE_CURRENT_MESSAGE = 0x02,
	RPMI_REQFWD_SRV_COMPLETE_CURRENT_MESSAGE = 0x03,
	RPMI_REQFWD_SRV_MAX_COUNT,
};

/* REQFWD_RETRIEVE_CURRENT_MESSAGE request data */
struct rpmi_reqfwd_retrieve_current_message_req {
	uint32_t start_index;
};

/* REQFWD_RETRIEVE_CURRENT_MESSAGE response data */
struct rpmi_reqfwd_retrieve_current_message_resp {
	int32_t status;
	uint32_t remaining;
	uint32_t returned;
	uint8_t request_message[];
};

/* REQFWD_COMPLETE_CURRENT_MESSAGE response data */
struct rpmi_reqfwd_complete_current_message_resp {
	int32_t status;
	uint32_t num_messages;
};

/*
 * Return to the untrusted domain with the result in the arguments and take
 * its next request from the REQUEST_FORWARD channel of the calling hart.
 */
void __noreturn thread_return_to_udomain_by_sbi_mpxy(unsigned long arg0,
						     unsigned long arg1,
						     unsigned long arg2,
						     unsigned long arg3,
						     unsigned long arg4,
						     unsigned long arg5);

#endif /*__ASSEMBLER__*/
#endif /*defined(CFG_RISCV_SBI_MPXY_RPMI_REQFWD)*/
#endif /*__SBI_MPXY_REQFWD_H*/
