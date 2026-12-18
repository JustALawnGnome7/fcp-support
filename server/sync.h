// SPDX-FileCopyrightText: 2024 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "device.h"

/* The sync category's notification bit (event bit 3) */
#define SYNC_NOTIFY 0x00000008

void add_sync_control(struct fcp_device *device);
