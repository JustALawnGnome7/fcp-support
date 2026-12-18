// SPDX-FileCopyrightText: 2024 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdint.h>

#include "device.h"

int init_output_controls(struct fcp_device *device);

int read_follow_control(
  struct fcp_device    *device,
  struct control_props *props,
  int                  *value
);

struct control_props *follow_switch(
  struct fcp_device    *device,
  struct control_props *props
);

void follow_sync(struct fcp_device *device, uint32_t notification);

void follow_control_written(
  struct fcp_device    *device,
  struct control_props *written
);
