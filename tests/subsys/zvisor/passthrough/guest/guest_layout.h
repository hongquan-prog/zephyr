/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZVISOR_TEST_PASSTHROUGH_GUEST_LAYOUT_H_
#define ZVISOR_TEST_PASSTHROUGH_GUEST_LAYOUT_H_

/*
 * Mailbox in vm0_ram outside the payload. VM create, reset and restart clear
 * it with the rest of private RAM, so every boot starts from zero.
 *
 * The Guest status words and the Host command word are 2 KiB apart, the
 * largest cache writeback granule, so Host cache maintenance on one never
 * overwrites the other.
 */
#define GUEST_RAM_GPA        0x40000000
#define GUEST_MAILBOX_OFFSET 0x100000
#define GUEST_MAILBOX        (GUEST_RAM_GPA + GUEST_MAILBOX_OFFSET)

/* Guest status words, written only by the Guest. */
#define GUEST_PID            0x00
#define GUEST_ARMED          0x04
#define GUEST_IRQ0           0x08
#define GUEST_ARMED1         0x0c
#define GUEST_IRQ1           0x10
#define GUEST_LEFT_PENDING   0x14
#define GUEST_ERR            0x18
#define GUEST_LAST_ERR       0x1c
#define GUEST_STATUS_SIZE    0x20

/* Host command word, written only by the Host; zero means no command. */
#define GUEST_CMD            0x800
#define GUEST_CMD_LEAVE_PENDING 'L'

#endif /* ZVISOR_TEST_PASSTHROUGH_GUEST_LAYOUT_H_ */
