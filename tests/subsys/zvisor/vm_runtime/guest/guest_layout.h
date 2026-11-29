/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZVISOR_TEST_VM_RUNTIME_GUEST_LAYOUT_H_
#define ZVISOR_TEST_VM_RUNTIME_GUEST_LAYOUT_H_

/*
 * Mailbox in vm0_ram outside the payload. VM create, reset and restart clear
 * it with the rest of private RAM, so every boot starts from zero.
 *
 * The Guest status words and the Host command word are 2 KiB apart, the
 * largest cache writeback granule, so Host cache maintenance on one never
 * overwrites the other.
 */
#define GUEST_RAM_GPA        0x40000000
#define GUEST_MAILBOX_OFFSET 0x120000
#define GUEST_MAILBOX        (GUEST_RAM_GPA + GUEST_MAILBOX_OFFSET)

/* Guest status words: event counters written only by the Guest. */
#define GUEST_BOOTS          0x00
#define GUEST_WAITS          0x04
#define GUEST_ECHOES         0x08
#define GUEST_BUSY           0x0c
#define GUEST_WFE            0x10
#define GUEST_SPIN           0x14
#define GUEST_SECONDARY      0x18
#define GUEST_UNEXPECTED     0x1c
#define GUEST_SUSPEND        0x20
#define GUEST_VTIMER         0x24
#define GUEST_VTIMER_PENDING 0x28
#define GUEST_VTIMER_LONG    0x2c
#define GUEST_PSCI_SEQ       0x30
#define GUEST_PSCI_RESULT    0x34
#define GUEST_STATUS_SIZE    0x38

/*
 * Host command word, written only by the Host: the command byte in bits
 * [7:0] and a sequence number in bits [31:8], so the Guest consumes every
 * command exactly once.
 */
#define GUEST_CMD            0x800

#endif /* ZVISOR_TEST_VM_RUNTIME_GUEST_LAYOUT_H_ */
