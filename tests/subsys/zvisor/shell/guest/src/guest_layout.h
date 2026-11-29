/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZVISOR_TEST_SHELL_GUEST_LAYOUT_H_
#define ZVISOR_TEST_SHELL_GUEST_LAYOUT_H_

/*
 * Status words at a fixed offset in Guest RAM, above the Guest image. The
 * Guest has no malloc arena, so Zephyr leaves this memory alone; VM create,
 * reset and restart clear it with the rest of private RAM.
 */
#define GUEST_STATUS_OFFSET 0x1f0000U
#define GUEST_STATUS_SIZE   0x8U
#define GUEST_READY         0x0U
#define GUEST_HEARTBEAT     0x4U

/* "ZVRD", written once per boot. */
#define GUEST_READY_MAGIC   0x5a565244U

#endif /* ZVISOR_TEST_SHELL_GUEST_LAYOUT_H_ */
