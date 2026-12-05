# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import re
import time

from twister_harness import DeviceAdapter, Shell


def guest_uptime(dut: DeviceAdapter) -> int:
    dut.clear_buffer()
    dut.write(b"kernel uptime\n")
    lines = dut.readlines_until(regex=r"Uptime: \d+ ms", timeout=10)
    match = re.search(r"Uptime: (\d+) ms", "\n".join(lines))
    assert match is not None
    return int(match.group(1))


def test_uart_passthrough(dut: DeviceAdapter):
    dut.readlines_until(regex=r"ZVisor Guest ready: 1 CPUs", timeout=30)
    guest = Shell(dut, prompt="guest:~$", timeout=20)
    assert guest.wait_for_prompt()
    before = guest_uptime(dut)
    time.sleep(0.1)
    assert guest_uptime(dut) > before, "Guest timer stopped advancing"
