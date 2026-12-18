// SPDX-FileCopyrightText: 2024-2026 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "device.h"

/* Common control read/write functions used by all control types */

/* ALSA value <-> inverted device representation (see value_invert in struct control_props) */
int invert_control_value(
  const struct control_props *props,
  int                         value
);

void parse_control_invert(
  struct json_object   *control_config,
  struct control_props *props
);

/* ALSA map "values" array -> enum names (+ explicit device values, for the object form) */
int parse_control_enum_values(
  struct json_object   *values,
  struct control_props *props
);

int read_data_control(
  struct fcp_device    *device,
  struct control_props *props,
  int                  *value
);

int write_data_control(
  struct fcp_device    *device,
  struct control_props *props,
  int                   value
);

int write_data_control_tables(
  struct fcp_device    *device,
  struct control_props *props,
  int                   value
);

int read_bitmap_data_control(
  struct fcp_device    *device,
  struct control_props *props,
  int                  *value
);

int write_bitmap_data_control(
  struct fcp_device    *device,
  struct control_props *props,
  int                   value
);

/* Mix output label: 0-25 -> "A".."Z", then "AA", "AB", ... (bijective base 26,
 * the spreadsheet-column scheme).  Devices with more than 26 mixes exist -- the
 * Thunderbolt Red 8Line has 32 -- and the obvious 'A' + i runs straight off the
 * end of the alphabet into "Mix [", "Mix \\", "Mix ]".  That is not merely ugly:
 * GKeyFile rejects '[' and ']' in a key name, so a client storing control state
 * in one (alsa-scarlett-gui does) silently drops those mixes.  Returns buf. */
char *mix_output_label(int index, char *buf, size_t len);

int devmap_type_to_data_type(const char *type);
int devmap_member_type_to_data_type(
  struct fcp_device *device,
  const char        *type
);
int devmap_type_to_data_type_with_width(const char *type, int width);

int find_member_by_path(
  struct fcp_device   *device,
  const char          *path,
  struct json_object **found_member,
  const char         **member_type,
  int                 *total_offset,
  bool                 allow_missing
);

int find_member_by_path_with_notify(
  struct fcp_device   *device,
  const char          *path,
  struct json_object **found_member,
  const char         **member_type,
  int                 *total_offset,
  int                 *notify_device,
  int                 *notify_client,
  bool                 allow_missing
);

int read_bytes_control(
  struct fcp_device    *device,
  struct control_props *props,
  void                 *data,
  size_t                size
);

int write_bytes_control(
  struct fcp_device    *device,
  struct control_props *props,
  const void           *data,
  size_t                size
);
