// SPDX-FileCopyrightText: 2024-2026 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <alsa/asoundlib.h>
#include <json-c/json.h>

#include "mix.h"
#include "mux.h"

#define CATEGORY_DATA  0x01
#define CATEGORY_SYNC  0x02
#define CATEGORY_MIX   0x03
#define CATEGORY_MUX   0x04

// bit 0 = signed
#define DATA_TYPE_UINT8  0x02
#define DATA_TYPE_INT8   0x03
#define DATA_TYPE_UINT16 0x04
#define DATA_TYPE_INT16  0x05
#define DATA_TYPE_UINT32 0x08

struct control_manager {
  struct control_props *controls;
  int                  num_controls;
  int                  capacity;
};

struct fcp_device {
  int                     card_num;
  uint16_t                usb_vid;
  uint16_t                usb_pid;
  char                   *map_key;  /* per-model key for map filenames: USB pid ("821d") or
                                       a Clarett Thunderbolt map stem ("clarett-8prex"), from
                                       the FCP model ID via fcp-models.json, else the slug */
  snd_ctl_t              *ctl;
  snd_hwdep_t            *hwdep;
  json_object            *devmap;
  json_object            *fam;
  int                     ctl_fd;
  int                     hwdep_fd;
  fd_set                  rfds;
  int                     mix_input_count;
  int                     mix_output_count;
  int                     mix_input_control_count;
  struct mix_cache_entry *mix_cache;
  struct mux_cache       *mux_cache;
  int                     meter_band;     /* 0=single, 1=double, 2=quad speed; see meter.c */
  int                     meter_per_rate; /* map carries peak-index-m/-h, so the rate is worth polling */
  struct control_manager  ctrl_mgr;
  /* "flash-save-command" in the ALSA map: the DATA_CMD value that stores the
   * device's settings in flash (0 = the map has none, never save). A
   * client's write schedules it SAVE_DELAY_MS after the last one;
   * save_due is then the CLOCK_MONOTONIC deadline in ms. */
  int                     save_command;
  long long               save_due;
};

struct control_props {
  char  *name;
  int    array_index;
  int    interface;
  int    type;
  int    data_type;
  int    category;
  int    min;
  int    max;
  int    step;
  int    link;
  const unsigned int *tlv;
  char **enum_names;
  int   *enum_values;
  int    enum_count;

  // if non-zero, the control covers only these bits of the member;
  // other bits are preserved on write
  unsigned int mask;
  int    read_only;
  /* Inverted storage: some devices store a magnitude that runs opposite to the ALSA value, e.g.
   * the Focusrite Clarett Thunderbolt line stores output volume as an unsigned ATTENUATION byte
   * (0 = unity, 127 = -127 dB) where the Scarlett 4th gen stores a signed dB byte. When
   * value_invert is set, device = -alsa (and the reverse), so the ALSA side keeps its natural
   * ascending dB range and its DB_MINMAX TLV stays valid. Zero-defaults to identity, so control
   * creators that don't set it are unaffected. */
  int    value_invert;
  int    notify_client;
  int    notify_device;
  int    offset;
  int    component_count;  // >0 for multi-component controls
  int   *offsets;          // offsets of each component
  int   *data_types;       // types of each component
  /* Further members that receive the same value whenever the control is written (the map's
   * "mirror" list). For one setting the device stores in more than one field, e.g. the Clarett
   * and Red S/PDIF connector, which the vendor's descriptor backs with an input AND an output
   * field. Reads come from the control's own member only. */
  int    mirror_count;
  int   *mirror_offsets;
  int   *mirror_data_types;
  /* NULL, or per mirror member the bit it receives (an output control's "mirror": its output's
   * enable bits, set and cleared with the control) instead of the whole value. */
  int   *mirror_bits;
  /* The device map member's "tables": { "offsets": [...], "rows": { "<value>": [[...], ...] } }.
   * Writing the control's value also writes that value's rows, one byte array per offset, under
   * the same commit: e.g. the Clarett 8PreX's front-panel meter source, whose channel tables per
   * sample-rate band the device does not derive from the selector. NULL = none. */
  struct json_object *tables;
  /* "hw-follow" on an output control: while the output's SW/HW switch (the control named
   * follow_sw_name; follow_sw is its index, -1 until found) is set, the control shows the source
   * member (the front-panel knob) instead of its own, and writes to it are put back. With
   * follow_write, the source is also written into the control's own member whenever the source
   * changes and when the switch is set. follow_src_offset 0 = not a follower. */
  int    follow_src_offset;
  int    follow_src_data_type;
  int    follow_write;
  char  *follow_sw_name;
  int    follow_sw;
  /* A control whose element follows another setting (an input control's "select" in the device
   * map): every read and write first reads the selector field at select_offset, then addresses
   * element array_index + select_stride * selector of the control's member. For a preamp that keeps
   * one gain per input mode -- the Focusrite Red's mic/line/inst gain bytes, chosen by the mode
   * byte. A selector at or past select_count is treated as 0. select_count 0 = no selector. */
  int    select_count;
  int    select_offset;
  int    select_data_type;
  int    select_stride;
  int    size;            // for BYTES controls
  int    value;
  void  *bytes_value;      // for BYTES controls - stores current value
  int    (*read_func)(struct fcp_device *, struct control_props *, int *);
  int    (*write_func)(struct fcp_device *, struct control_props *, int);
  int    (*read_bytes_func)(struct fcp_device *, struct control_props *, void *, size_t);
  int    (*write_bytes_func)(struct fcp_device *, struct control_props *, const void *, size_t);
};

/* What a write_func may return besides 0 (written; the caller
 * commits) or an error
 */
#define WRITE_PUT_BACK  1  /* nothing written; the value was put back */
#define WRITE_COMMITTED 2  /* written and already committed */

void remove_all_user_controls(struct fcp_device *device);
int add_user_control(struct fcp_device *device, struct control_props *props);
