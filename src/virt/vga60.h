// SPDX-License-Identifier: GPL-2.0-only
//
// This file is part of ReBIOS.
// Copyright (C) 2026 Mintsuki and contributors

#ifndef VIRT__VGA60_H
#define VIRT__VGA60_H

// rebios.ini's vga_60hz: traps the real VGA's timing registers and runs its
// 400-line (70 Hz) modes with 640x480's 60 Hz timing. Before the guest runs.
void vga60_init(void);

#endif
