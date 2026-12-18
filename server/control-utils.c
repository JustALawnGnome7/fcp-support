// SPDX-FileCopyrightText: 2024-2026 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "control-utils.h"
#include "fcp.h"
#include "log.h"

int find_member_by_path(
  struct fcp_device   *device,
  const char          *path,
  struct json_object **found_member,
  const char         **member_type,
  int                 *total_offset,
  bool                 allow_missing
) {
  return find_member_by_path_with_notify(
    device, path, found_member, member_type, total_offset,
    NULL, NULL, allow_missing
  );
}

int find_member_by_path_with_notify(
  struct fcp_device   *device,
  const char          *path,
  struct json_object **found_member,
  const char         **member_type,
  int                 *total_offset,
  int                 *notify_device,
  int                 *notify_client,
  bool                 allow_missing
) {
  struct json_object *structs, *current_struct, *current_members;
  char *path_copy = strdup(path);
  char *token, *saveptr;
  const char *current_type = "APP_SPACE";
  *total_offset = 0;

  /* Track last non-null notify values */
  int last_notify_device = 0;
  int last_notify_client = 0;

  if (!json_object_object_get_ex(device->devmap, "structs", &structs)) {
    log_error("Cannot find structs in device map");
    free(path_copy);
    return -1;
  }

  /* Start with APP_SPACE */
  if (!json_object_object_get_ex(structs, "APP_SPACE", &current_struct) ||
      !json_object_object_get_ex(current_struct, "members", &current_members)) {
    log_error("Cannot find APP_SPACE members");
    free(path_copy);
    return -1;
  }

  struct json_object *member = NULL;

  /* Walk the dot-separated path */
  token = strtok_r(path_copy, ".", &saveptr);
  while (token != NULL) {
    if (!json_object_object_get_ex(current_members, token, &member)) {
      if (!allow_missing)
        log_error("Cannot find member %s", token);
      free(path_copy);
      return -1;
    }

    /* Add this member's offset */
    *total_offset += json_object_get_int(json_object_object_get(member, "offset"));

    /* Track notify values - use this member's value if non-null */
    struct json_object *nd = json_object_object_get(member, "notify-device");
    struct json_object *nc = json_object_object_get(member, "notify-client");
    if (nd && !json_object_is_type(nd, json_type_null))
      last_notify_device = json_object_get_int(nd);
    if (nc && !json_object_is_type(nc, json_type_null))
      last_notify_client = json_object_get_int(nc);

    /* Get the member's type */
    current_type = json_object_get_string(json_object_object_get(member, "type"));

    /* More path components? Look up next struct */
    token = strtok_r(NULL, ".", &saveptr);
    if (token != NULL) {
      if (!json_object_object_get_ex(structs, current_type, &current_struct) ||
          !json_object_object_get_ex(current_struct, "members", &current_members)) {
        log_error("Cannot find struct '%s' members", current_type);
        free(path_copy);
        return -1;
      }
    }
  }

  free(path_copy);
  *found_member = member;
  *member_type = current_type;
  if (notify_device)
    *notify_device = last_notify_device;
  if (notify_client)
    *notify_client = last_notify_client;
  return 0;
}

char *mix_output_label(int index, char *buf, size_t len) {
  char tmp[8];
  int n = 0;

  if (index < 0)
    index = 0;

  /* bijective base 26, least-significant letter first */
  do {
    tmp[n++] = 'A' + index % 26;
    index = index / 26 - 1;
  } while (index >= 0 && n < (int)sizeof(tmp));

  int i = 0;
  while (n > 0 && i < (int)len - 1)
    buf[i++] = tmp[--n];
  buf[i] = '\0';

  return buf;
}

int devmap_type_to_data_type(const char *type) {
  if (!strcmp(type, "bool"))
    return DATA_TYPE_UINT8;

  if (!strcmp(type, "uint8"))
    return DATA_TYPE_UINT8;
  if (!strcmp(type, "uint16"))
    return DATA_TYPE_UINT16;
  if (!strcmp(type, "uint32"))
    return DATA_TYPE_UINT32;

  if (!strcmp(type, "int8"))
    return DATA_TYPE_INT8;
  if (!strcmp(type, "int16"))
    return DATA_TYPE_INT16;

  log_error("Unhandled data type %s", type);
  exit(1);
}

/* Convert a devmap member type to a data type, resolving enum-typed
 * members through the devmap enums table to their underlying type
 * (uint8 if the enum does not specify one) */
int devmap_member_type_to_data_type(
  struct fcp_device *device,
  const char        *type
) {
  struct json_object *enums, *enum_def, *underlying;

  if (json_object_object_get_ex(device->devmap, "enums", &enums) &&
      json_object_object_get_ex(enums, type, &enum_def)) {
    if (json_object_object_get_ex(enum_def, "type", &underlying))
      type = json_object_get_string(underlying);
    else
      type = "uint8";
  }

  return devmap_type_to_data_type(type);
}

/* Convert a devmap type to a data type, overriding the width */
int devmap_type_to_data_type_with_width(const char *type, int width) {
  int ret = 0;
  if (width == 1)
    ret = DATA_TYPE_UINT8;
  else if (width == 2)
    ret = DATA_TYPE_UINT16;
  else if (width == 4)
    ret = DATA_TYPE_UINT32;
  else {
    log_error("Unhandled width %d", width);
    exit(1);
  }
  if (strncmp(type, "int", 3) == 0)
    ret |= 1;
  return ret;
}

static int read_single_data_control(
  struct fcp_device    *device,
  struct control_props *props,
  int                   data_type,
  int                   offset,
  int                   array_index,
  int                  *value
) {
  int width;

  if (data_type == DATA_TYPE_UINT8 ||
      data_type == DATA_TYPE_INT8) {
    width = 1;
  } else if (data_type == DATA_TYPE_UINT16 ||
             data_type == DATA_TYPE_INT16) {
    width = 2;
  } else if (data_type == DATA_TYPE_UINT32) {
    width = 4;
  } else {
    log_error("Invalid data type %d for control %s", data_type, props->name);
    return -1;
  }
  bool is_signed = data_type & 1;

  return fcp_data_read(
    device->hwdep,
    offset + array_index * width,
    width,
    is_signed,
    value
  );
}

/* Bring a value read from the device into what the ALSA control can
 * hold. A device field can carry values the control was not declared
 * for: autogainInProgress is a state code in a field the device map
 * describes as a bool, and it reads 3 while autogain is running.
 * snd_ctl_elem_write() rejects the whole control update when a value
 * is out of range, leaving the control stale, so a boolean is reduced
 * to set or clear here.
 */
static int value_for_control(struct control_props *props, int value) {
  if (props->type != SND_CTL_ELEM_TYPE_BOOLEAN)
    return value;

  return !!value;
}

/* Convert between the ALSA value and the stored device value for controls whose device
 * representation runs backwards (see value_invert in struct control_props). The mapping is an
 * involution, so one function serves both directions; identity when value_invert is unset.
 * Applied only to single-value controls: multi-component controls are read-only aggregates
 * (firmware version and friends) with no meaningful inversion.
 */
int invert_control_value(const struct control_props *props, int value) {
  if (!props->value_invert)
    return value;

  return -value;
}

/* Read the invert configuration for an int control from an ALSA map entry: "invert": true stores
 * the negated value, the -gain <-> +attenuation case.
 */
void parse_control_invert(struct json_object *control_config, struct control_props *props) {
  struct json_object *invert;

  if (!json_object_object_get_ex(control_config, "invert", &invert) ||
      !json_object_get_boolean(invert))
    return;

  props->value_invert = 1;
}

/* Parse an ALSA map "values" array into enum names, and — for the object form — the device values
 * they correspond to.
 *
 * Two forms, both already used by global-controls.c:
 *   ["Off", "On"]                                    device value == index
 *   [{"name": "Line", "value": 1}, ...]              device value given explicitly
 *
 * The explicit form is needed whenever the device's encoding is not 0..N-1, e.g. a preamp mode byte
 * where {Mic=0, Line=1, Inst=2} is the line-wide encoding but a particular model can only select
 * Line and Inst (the mic path being selected by the jack, not by software). Listing a value the
 * hardware cannot be put into, purely to keep the indices aligned, would offer the user a setting
 * that does nothing.
 *
 * Returns 0 on success, -1 on error (props->enum_names is freed on failure).
 */
int parse_control_enum_values(
  struct json_object   *values,
  struct control_props *props
) {
  int count = json_object_array_length(values);

  if (count <= 0) {
    log_error("Empty values array for enum %s", props->name);
    return -1;
  }

  props->type = SND_CTL_ELEM_TYPE_ENUMERATED;
  props->enum_count = count;
  props->enum_names = calloc(count, sizeof(char *));
  if (!props->enum_names) {
    log_error("Cannot allocate memory for enum names");
    return -1;
  }

  /* The first element decides the form for the whole array */
  int explicit_values =
    json_object_get_type(json_object_array_get_idx(values, 0)) == json_type_object;

  if (explicit_values) {
    props->enum_values = calloc(count, sizeof(int));
    if (!props->enum_values) {
      log_error("Cannot allocate memory for enum values");
      goto fail;
    }
  }

  for (int i = 0; i < count; i++) {
    struct json_object *entry = json_object_array_get_idx(values, i);
    struct json_object *name = entry, *val;

    if (explicit_values &&
        !json_object_object_get_ex(entry, "name", &name)) {
      log_error("Cannot find name in enum value %d of %s", i, props->name);
      goto fail;
    }

    props->enum_names[i] = strdup(json_object_get_string(name));
    if (!props->enum_names[i]) {
      log_error("Cannot allocate memory for enum name");
      goto fail;
    }

    if (explicit_values)
      props->enum_values[i] =
        json_object_object_get_ex(entry, "value", &val)
          ? json_object_get_int(val) : i;
  }

  return 0;

fail:
  for (int i = 0; i < count; i++)
    free(props->enum_names[i]);
  free(props->enum_names);
  free(props->enum_values);
  props->enum_names = NULL;
  props->enum_values = NULL;
  return -1;
}

/* The element of the member a control addresses right now: its own array_index, moved along by
 * the selector for a control with one (see select_count in struct control_props).
 */
static int data_control_index(
  struct fcp_device    *device,
  struct control_props *props,
  int                  *index
) {
  int selector, width, err;

  *index = props->array_index;
  if (!props->select_count)
    return 0;

  width = props->select_data_type == DATA_TYPE_UINT8  ||
          props->select_data_type == DATA_TYPE_INT8   ? 1 :
          props->select_data_type == DATA_TYPE_UINT16 ||
          props->select_data_type == DATA_TYPE_INT16  ? 2 : 4;

  err = fcp_data_read(
    device->hwdep, props->select_offset, width,
    props->select_data_type & 1, &selector
  );
  if (err < 0)
    return err;

  if (selector < 0 || selector >= props->select_count)
    selector = 0;

  *index += props->select_stride * selector;
  return 0;
}

int read_data_control(struct fcp_device *device, struct control_props *props, int *value) {
  if (!props->component_count) {
    int read_value, index, err;

    err = data_control_index(device, props, &index);
    if (err < 0)
      return err;

    err = read_single_data_control(
      device, props,
      props->data_type, props->offset, index,
      &read_value
    );

    if (err < 0)
      return err;

    if (props->mask)
      read_value &= props->mask;

    /* For enumerated controls with explicit values, map the value
     * back to the index
     */
    if (props->type == SND_CTL_ELEM_TYPE_ENUMERATED && props->enum_values) {
      for (int i = 0; i < props->enum_count; i++) {
        if (props->enum_values[i] == read_value) {
          log_debug("Read %s as %s (%d)", props->name, props->enum_names[i], i);
          *value = i;
          return 0;
        }
      }
      log_error(
        "Invalid enumerated value %d for control %s",
        read_value, props->name
      );
      return -1;
    }

    /* Undo the device's storage encoding first, then fit the result to what
     * the control can hold: inverting is what makes the value mean anything in
     * the control's terms, so it has to happen before the range is enforced.
     */
    *value = value_for_control(props, invert_control_value(props, read_value));
    return 0;
  }

  for (int i = 0; i < props->component_count; i++) {
    int offset = props->offsets[i];
    int data_type = props->data_types[i];

    int err = read_single_data_control(
      device, props,
      data_type, offset, props->array_index,
      &value[i]
    );
    if (err < 0)
      return err;

    value[i] = value_for_control(props, value[i]);
  }

  return 0;
}

/* Set or clear one bit of a mirror member (an output control's
 * "mirror"), keeping its other bits
 */
static int write_mirror_bit(
  struct fcp_device *device,
  int                offset,
  int                data_type,
  int                bit,
  int                value
) {
  int width =
    data_type == DATA_TYPE_UINT8  || data_type == DATA_TYPE_INT8  ? 1 :
    data_type == DATA_TYPE_UINT16 || data_type == DATA_TYPE_INT16 ? 2 : 4;
  int current;

  int err = fcp_data_read(device->hwdep, offset, width, false, &current);
  if (err < 0)
    return err;

  if (value)
    current |= 1 << bit;
  else
    current &= ~(1 << bit);

  return fcp_data_write(device->hwdep, offset, width, current);
}

/* The mirror members of a control with mirror bits */
static int write_mirror_bits(
  struct fcp_device    *device,
  struct control_props *props,
  int                   value
) {
  for (int i = 0; i < props->mirror_count; i++) {
    int err = write_mirror_bit(
      device, props->mirror_offsets[i], props->mirror_data_types[i],
      props->mirror_bits[i], value
    );
    if (err < 0)
      return err;
  }
  return 0;
}

int write_data_control(struct fcp_device *device, struct control_props *props, int value) {
  int width = 0;

  if (props->read_only) {
    log_error("Read-only control %s cannot be written", props->name);
    return -1;
  }

  if (!props->offset) {
    log_error("Control %s has no offset", props->name);
    return -1;
  }

  if (props->component_count) {
    log_error("Multi-component control %s cannot be written", props->name);
    return -1;
  }

  /* For enumerated controls with explicit values, map the index to
   * the value
   */
  if (props->type == SND_CTL_ELEM_TYPE_ENUMERATED && props->enum_values) {
    if (value < 0 || value >= props->enum_count) {
      log_error("Invalid enumerated value %d for control %s",
                value, props->name);
      return -1;
    }
    value = props->enum_values[value];
  }

  /* Into the device's storage encoding before anything below combines this
   * with bits the device already holds (the mirror of the read path).
   */
  value = invert_control_value(props, value);

  /* Masked controls only cover some bits of the member: read the
   * current value and preserve the other bits
   */
  if (props->mask) {
    int current;

    /* A switch holds 0/1, but its bit need not be bit 0: set means
     * the whole mask (the mirror of the read path's reduction to 0/1).
     * Without this, a switch on any higher bit always wrote 0.
     */
    if (props->type == SND_CTL_ELEM_TYPE_BOOLEAN)
      value = value ? props->mask : 0;

    int err = read_single_data_control(
      device, props,
      props->data_type, props->offset, props->array_index,
      &current
    );
    if (err < 0)
      return err;

    value = (current & ~props->mask) | (value & props->mask);
  }

  if (props->data_type == DATA_TYPE_UINT8 ||
      props->data_type == DATA_TYPE_INT8) {
    width = 1;
  } else if (props->data_type == DATA_TYPE_UINT16 ||
             props->data_type == DATA_TYPE_INT16) {
    width = 2;
  } else if (props->data_type == DATA_TYPE_UINT32) {
    width = 4;
  } else {
    log_error("Invalid data type %d for control %s",
              props->data_type, props->name);
    return -1;
  }

  int index;
  int err = data_control_index(device, props, &index);
  if (err < 0)
    return err;

  int offset = props->offset + index * width;
  err = fcp_data_write(device->hwdep, offset, width, value);
  if (err < 0)
    return err;

  /* The same value into each mirror member (never masked: the map
   * parser refuses a mask with a mirror). The caller's single commit
   * covers them all.
   */
  if (props->mirror_bits)
    return write_mirror_bits(device, props, value);

  for (int i = 0; i < props->mirror_count; i++) {
    int type = props->mirror_data_types[i];
    int mirror_width =
      type == DATA_TYPE_UINT8  || type == DATA_TYPE_INT8  ? 1 :
      type == DATA_TYPE_UINT16 || type == DATA_TYPE_INT16 ? 2 :
      type == DATA_TYPE_UINT32                            ? 4 : 0;

    if (!mirror_width) {
      log_error("Invalid mirror data type %d for control %s", type, props->name);
      return -1;
    }
    err = fcp_data_write(
      device->hwdep, props->mirror_offsets[i], mirror_width, value
    );
    if (err < 0)
      return err;
  }
  return 0;
}

/* write_data_control(), then the rows the member's "tables" give for
 * the value written; the caller's commit covers them all
 */
int write_data_control_tables(
  struct fcp_device    *device,
  struct control_props *props,
  int                   value
) {
  struct json_object *offsets, *rows, *row_set;
  char key[16];

  int err = write_data_control(device, props, value);
  if (err < 0)
    return err;

  if (props->type == SND_CTL_ELEM_TYPE_ENUMERATED && props->enum_values &&
      value >= 0 && value < props->enum_count)
    value = props->enum_values[value];

  snprintf(key, sizeof(key), "%d", value);
  if (!json_object_object_get_ex(props->tables, "offsets", &offsets) ||
      !json_object_object_get_ex(props->tables, "rows", &rows) ||
      !json_object_object_get_ex(rows, key, &row_set)) {
    log_error("%s: no tables for value %d", props->name, value);
    return 0;
  }

  int count = json_object_array_length(offsets);
  if (json_object_array_length(row_set) != count) {
    log_error("%s: %d tables for value %d, expected %d", props->name,
              (int)json_object_array_length(row_set), value, count);
    return -EINVAL;
  }

  for (int i = 0; i < count; i++) {
    struct json_object *row = json_object_array_get_idx(row_set, i);
    int len = json_object_array_length(row);
    unsigned char buf[len];

    for (int j = 0; j < len; j++)
      buf[j] = json_object_get_int(json_object_array_get_idx(row, j));

    err = fcp_data_write_buf(
      device->hwdep,
      json_object_get_int(json_object_array_get_idx(offsets, i)),
      len, buf
    );
    if (err < 0)
      return err;
  }

  return 0;
}

int read_bitmap_data_control(
  struct fcp_device    *device,
  struct control_props *props,
  int                  *value
) {
  if (!props->offset) {
    log_error("Control %s has no offset", props->name);
    return -1;
  }

  int width;
  if (props->data_type == DATA_TYPE_UINT8 ||
      props->data_type == DATA_TYPE_INT8) {
    width = 1;
  } else if (props->data_type == DATA_TYPE_UINT16 ||
             props->data_type == DATA_TYPE_INT16) {
    width = 2;
  } else if (props->data_type == DATA_TYPE_UINT32) {
    width = 4;
  } else {
    log_error("Invalid data type %d for control %s",
              props->data_type, props->name);
    return -1;
  }

  int read_value;

  int err = fcp_data_read(device->hwdep, props->offset, width, false, &read_value);
  if (err < 0)
    return err;

  *value = (read_value >> props->array_index) & 1;

  return 0;
}

int write_bitmap_data_control(
  struct fcp_device    *device,
  struct control_props *props,
  int                   value
) {
  if (props->read_only) {
    log_error("Read-only control %s cannot be written", props->name);
    return -1;
  }

  if (!props->offset) {
    log_error("Control %s has no offset", props->name);
    return -1;
  }

  int width;
  if (props->data_type == DATA_TYPE_UINT8 ||
      props->data_type == DATA_TYPE_INT8) {
    width = 1;
  } else if (props->data_type == DATA_TYPE_UINT16 ||
             props->data_type == DATA_TYPE_INT16) {
    width = 2;
  } else if (props->data_type == DATA_TYPE_UINT32) {
    width = 4;
  } else {
    log_error("Invalid data type %d for control %s",
              props->data_type, props->name);
    return -1;
  }

  int read_value;

  int err = fcp_data_read(device->hwdep, props->offset, width, false, &read_value);
  if (err < 0)
    return err;

  int mask = 1 << props->array_index;
  if (value)
    read_value |= mask;
  else
    read_value &= ~mask;

  err = fcp_data_write(device->hwdep, props->offset, width, read_value);
  if (err < 0)
    return err;

  /* The caller's single commit covers the mirror bits too */
  return write_mirror_bits(device, props, value);
}

int read_bytes_control(
  struct fcp_device    *device,
  struct control_props *props,
  void                 *data,
  size_t                size
) {
  if (!props->offset) {
    log_error("Control %s has no offset", props->name);
    return -1;
  }

  if (size != props->size) {
    log_error(
      "Size mismatch for control %s: expected %d, got %zu",
      props->name, props->size, size
    );
    return -1;
  }

  return fcp_data_read_buf(device->hwdep, props->offset, size, data);
}

int write_bytes_control(
  struct fcp_device    *device,
  struct control_props *props,
  const void           *data,
  size_t                size
) {
  if (props->read_only) {
    log_error("Read-only control %s cannot be written", props->name);
    return -1;
  }

  if (!props->offset) {
    log_error("Control %s has no offset", props->name);
    return -1;
  }

  if (size != props->size) {
    log_error(
      "Size mismatch for control %s: expected %d, got %zu",
      props->name, props->size, size
    );
    return -1;
  }

  return fcp_data_write_buf(device->hwdep, props->offset, size, data);
}
