// SPDX-FileCopyrightText: 2024 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <json-c/json.h>

#include "device-ops.h"
#include "fcp.h"
#include "fcp-devmap.h"
#include "sync.h"
#include "input-controls.h"
#include "output-controls.h"
#include "global-controls.h"
#include "mix.h"
#include "mux.h"
#include "meter.h"
#include "server-version.h"
#include "control-utils.h"
#include "log.h"

#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))

// Get USB IDs from procfs - format is "VID:PID". Returns 0 on success, or
// -ENOENT if the card exposes no usbid at all, meaning it is not a USB device
// (e.g. a Clarett Thunderbolt card) and the caller should try another way of
// identifying it. A card that has a usbid which cannot be read or parsed stays
// a fatal error: that is a USB device we failed to identify, not a non-USB one.
static int get_usb_ids(int card_num, uint16_t *vid, uint16_t *pid) {
  char *proc_path;
  char usbid[10]; // VID:PID + newline + null
  FILE *f;

  if (asprintf(&proc_path, "/proc/asound/card%d/usbid", card_num) < 0) {
    log_error("Cannot allocate memory for proc path");
    exit(1);
  }

  f = fopen(proc_path, "r");
  if (!f) {
    free(proc_path);
    return -ENOENT;
  }

  if (!fgets(usbid, sizeof(usbid), f)) {
    log_error("Cannot read USB ID for card %d from %s", card_num, proc_path);
    exit(1);
  }
  fclose(f);

  int scan_vid, scan_pid;
  if (sscanf(usbid, "%x:%x", &scan_vid, &scan_pid) != 2) {
    log_error(
      "Cannot parse USB ID '%s' for card %d in %s",
      usbid,
      card_num,
      proc_path
    );
    exit(1);
  }

  if (scan_vid < 0 || scan_pid < 0 || scan_vid > 0xffff || scan_pid > 0xffff) {
    log_error(
      "Invalid USB ID '%s' for card %d in %s",
      usbid,
      card_num,
      proc_path
    );
    exit(1);
  }

  free(proc_path);

  *vid = scan_vid;
  *pid = scan_pid;
  return 0;
}

// Locate a data file by name, searching the environment override, the
// current directory, then the installed data directory. Returns the
// readable path, which the caller frees, or NULL.
static char *find_data_file(const char *filename) {
  const char *search_dirs[] = {
    getenv("FCP_SERVER_DATA_DIR"),
    NULL,
    DATADIR
  };

  for (size_t i = 0; i < ARRAY_SIZE(search_dirs); i++) {
    char *path;

    if (!search_dirs[i]) {
      path = strdup(filename);
      if (!path)
        continue;
    } else if (asprintf(&path, "%s/%s", search_dirs[i], filename) < 0) {
      continue;
    }

    if (access(path, R_OK) == 0)
      return path;

    free(path);
  }

  return NULL;
}

// The value of the first token in a card's space-separated components
// string that starts with prefix, as a malloc'd string, or NULL.
static char *component_value(const char *components, const char *prefix) {
  size_t plen = strlen(prefix);
  const char *p = components;

  while (*p) {
    size_t len = strcspn(p, " ");

    if (len > plen && strncmp(p, prefix, plen) == 0)
      return strndup(p + plen, len - plen);
    p += len;
    p += strspn(p, " ");
  }
  return NULL;
}

// The card's components string, malloc'd, or NULL.
static char *get_card_components(int card_num) {
  char card_name[16];
  snd_ctl_t *ctl;
  snd_ctl_card_info_t *info;
  char *components = NULL;

  snprintf(card_name, sizeof(card_name), "hw:%d", card_num);
  if (snd_ctl_open(&ctl, card_name, 0) < 0)
    return NULL;

  snd_ctl_card_info_alloca(&info);
  if (snd_ctl_card_info(ctl, info) == 0)
    components = strdup(snd_ctl_card_info_get_components(info));
  snd_ctl_close(ctl);
  return components;
}

// Look a device's "<family>:<model>" (four hex digits each) up in
// fcp-models.json, which names the map files each model uses. Returns
// the malloc'd map stem, or NULL if the table is missing (*have_table
// false) or does not list the model.
static char *lookup_fcp_model(const char *id, bool *have_table) {
  char *path = find_data_file("fcp-models.json");
  json_object *table, *models, *stem;
  char *out = NULL;

  *have_table = false;
  if (!path)
    return NULL;

  table = json_object_from_file(path);
  if (!table) {
    log_error("Cannot read %s: %s", path, json_util_get_last_err());
    free(path);
    return NULL;
  }
  free(path);
  *have_table = true;

  if (json_object_object_get_ex(table, "models", &models) &&
      json_object_object_get_ex(models, id, &stem) &&
      json_object_is_type(stem, json_type_string))
    out = strdup(json_object_get_string(stem));

  json_object_put(table);
  return out;
}

// The map key of a card driven by snd-clarett, the Clarett/Red Thunderbolt
// driver. The whole line shares PCI id 1cb5:0002, so the driver publishes
// what identifies the unit in the card's components string, as
// snd-usb-audio publishes "USB<vid>:<pid>":
//   "FCP<family>:<model>"  the unit's own MODEL_ID answer (hex), e.g.
//                          "FCP0001:0002" on a Clarett 8PreX
//   "Clarett:<slug>"       the model the driver picked, e.g.
//                          "Clarett:clarett-8prex"
// The model ID is looked up in fcp-models.json, which names the model's
// map files; the driver's slug is the fallback (an older driver, a unit
// that did not answer, or a model the table does not list) and wins a
// disagreement. Returns 0
// and a malloc'd key in *out, or -ENOENT if the card names neither.
static int get_clarett_map_key(int card_num, char **out) {
  char *components = get_card_components(card_num);
  char *fcp_id = NULL, *slug = NULL, *stem = NULL;
  unsigned int family, model;
  bool have_table;
  char id[16];

  if (!components)
    return -ENOENT;

  fcp_id = component_value(components, "FCP");
  slug = component_value(components, "Clarett:");
  free(components);

  if (fcp_id && sscanf(fcp_id, "%4x:%4x", &family, &model) == 2) {
    snprintf(id, sizeof(id), "%04x:%04x", family, model);
    stem = lookup_fcp_model(id, &have_table);
    if (stem) {
      log_debug("Model ID %s: map %s", id, stem);
      // Until a Red 4Pre or 8Pre has been read, it is not known whether
      // they report their own model IDs or their Line twin's; the driver
      // tells the twins apart by the unit's Thunderbolt controller, so it
      // wins a disagreement.
      if (slug && strcmp(slug, stem) != 0) {
        log_warning(
          "Model ID %s names map %s but the driver names %s; using %s",
          id, stem, slug, slug
        );
        free(stem);
        stem = NULL;
      }
    } else if (slug) {
      log_info(
        "Model ID %s: %s; using the driver's model %s",
        id,
        have_table ? "not in fcp-models.json" : "no fcp-models.json found",
        slug
      );
    }
  }
  free(fcp_id);

  if (stem) {
    free(slug);
    *out = stem;
    return 0;
  }
  if (!slug)
    return -ENOENT;
  log_debug("Model slug: %s", slug);
  *out = slug;
  return 0;
}

static int get_alsa_fd(const char *type, void *handle, int (*fd_count)(void*), int (*get_fds)(void*, struct pollfd*, unsigned int)) {
  struct pollfd pfds;
  int count = fd_count(handle);

  if (count != 1) {
    log_error("Invalid number of %s descriptors (%d)", type, count);
    exit(1);
  }

  int err = get_fds(handle, &pfds, 1);
  if (err < 0) {
    log_error("Cannot get %s descriptors: %s", type, snd_strerror(err));
    exit(1);
  }

  return pfds.fd;
}

static int open_alsa_device(struct fcp_device *device, const char *card_name) {
  int err;

  // Open ALSA control interface
  err = snd_ctl_open(&device->ctl, card_name, 0);
  if (err < 0) {
    log_error(
      "Cannot open control for card %s: %s",
      card_name,
      snd_strerror(err)
    );
    return err;
  }

  // Open ALSA hwdep interface
  err = snd_hwdep_open(&device->hwdep, card_name, 0);
  if (err < 0) {
    log_debug(
      "Cannot open hwdep for card %s: %s",
      card_name,
      snd_strerror(err)
    );
    snd_ctl_close(device->ctl);

    // Return ENOPROTOOPT if hwdep is not available (probably not an
    // FCP device or the driver is not loaded)
    if (err == -ENOENT)
      return -ENOPROTOOPT;

    return err;
  }

  return 0;
}

int device_init(int card_num, struct fcp_device *device) {
  char card_name[16];
  int err;

  // Clear device structure
  memset(device, 0, sizeof(*device));
  device->card_num = card_num;

  // Identify the device and build the per-model key used for map filenames.
  // USB devices expose /proc/asound/cardN/usbid and are keyed on the PID; the
  // Clarett Thunderbolt line shares one PCI id, so its driver identifies the
  // model in the card's components string instead (get_clarett_map_key()).
  if (get_usb_ids(card_num, &device->usb_vid, &device->usb_pid) == 0) {
    log_debug("USB ID: %04x:%04x", device->usb_vid, device->usb_pid);
    if (asprintf(&device->map_key, "%04x", device->usb_pid) < 0) {
      log_error("Cannot allocate memory for map key");
      return -ENOMEM;
    }
  } else if (get_clarett_map_key(card_num, &device->map_key) == 0) {
    log_info("Map key: %s", device->map_key);
  } else {
    // Neither a USB device nor one that names a model slug, so there is no key
    // to look a map up by and nothing to say about it. Distinct from
    // -ENOPROTOOPT, which means we identified the card but found no hwdep.
    log_debug("Card %d is not a USB audio device and names no model", card_num);
    return -ENODEV;
  }

  // Create ALSA device name and open interfaces
  snprintf(card_name, sizeof(card_name), "hw:%d", card_num);
  err = open_alsa_device(device, card_name);
  if (err < 0)
    return err;

  // Get file descriptors
  device->ctl_fd = get_alsa_fd("control", device->ctl,
                (void*)snd_ctl_poll_descriptors_count,
                (void*)snd_ctl_poll_descriptors);
  device->hwdep_fd = get_alsa_fd("hwdep", device->hwdep,
                  (void*)snd_hwdep_poll_descriptors_count,
                  (void*)snd_hwdep_poll_descriptors);

  // Initialise FCP protocol
  fcp_init(device->hwdep);

  return 0;
}

void init_control_manager(struct fcp_device *device) {
  const int initial_capacity = 8;

  struct control_manager *ctrl_mgr = &device->ctrl_mgr;

  ctrl_mgr->controls = calloc(initial_capacity, sizeof(struct control_props));
  if (!ctrl_mgr->controls) {
    log_error("Cannot allocate memory for control manager");
    exit(1);
  }
  ctrl_mgr->capacity = initial_capacity;
  ctrl_mgr->num_controls = 0;
}

int add_control(struct fcp_device *device, struct control_props *props) {
  struct control_manager *ctrl_mgr = &device->ctrl_mgr;

  if (ctrl_mgr->num_controls == ctrl_mgr->capacity) {
    int new_capacity = ctrl_mgr->capacity * 2;

    struct control_props *new_controls = realloc(
      ctrl_mgr->controls,
      new_capacity * sizeof(struct control_props)
    );
    if (!new_controls) {
      log_error("Cannot reallocate memory for control manager");
      exit(1);
    }
    ctrl_mgr->controls = new_controls;
    ctrl_mgr->capacity = new_capacity;
  }

  struct control_props *new_props = &ctrl_mgr->controls[ctrl_mgr->num_controls];
  *new_props = *props;
  new_props->name = strdup(props->name);
  if (!new_props->name) {
    log_error("Cannot allocate memory for control name");
    exit(1);
  }
  if (props->type == SND_CTL_ELEM_TYPE_ENUMERATED) {
    new_props->enum_names = malloc(props->enum_count * sizeof(char *));
    if (!new_props->enum_names) {
      log_error("Cannot allocate memory for enum names");
      exit(1);
    }
    for (int i = 0; i < props->enum_count; i++) {
      new_props->enum_names[i] = strdup(props->enum_names[i]);
      if (!new_props->enum_names[i]) {
        log_error("Cannot allocate memory for enum name");
        exit(1);
      }
    }
  }

  ctrl_mgr->num_controls++;

  add_user_control(device, new_props);

  return 0;
}

/* Find control by name */
struct control_props *find_control(
  struct fcp_device *device,
  const char        *name
) {
  struct control_manager *ctrl_mgr = &device->ctrl_mgr;

  for (int i = 0; i < ctrl_mgr->num_controls; i++)
    if (!strcmp(ctrl_mgr->controls[i].name, name))
      return &ctrl_mgr->controls[i];
  return NULL;
}

int device_init_controls(struct fcp_device *device) {
  // Remove any existing controls first
  remove_all_user_controls(device);

  init_control_manager(device);

  // Check and initialise subsystems based on capabilities
  int err;
  int supported;

  supported = fcp_cap_read(device->hwdep, FCP_OPCODE_CATEGORY_INIT);
  if (supported < 0 || !supported) {
    log_error("Device does not support required INIT category");
    return -EINVAL;
  }

  supported = fcp_cap_read(device->hwdep, FCP_OPCODE_CATEGORY_DATA);
  if (supported < 0 || !supported) {
    log_error("Device does not support required DATA category");
    return -EINVAL;
  }

  // Initialise optional subsystems

  if (fcp_cap_read(device->hwdep, FCP_OPCODE_CATEGORY_SYNC) > 0)
    add_sync_control(device);

  if (fcp_cap_read(device->hwdep, FCP_OPCODE_CATEGORY_METER) > 0)
    add_meter_control(device);

  if (fcp_cap_read(device->hwdep, FCP_OPCODE_CATEGORY_MIX) > 0)
    add_mix_controls(device);

  if (fcp_cap_read(device->hwdep, FCP_OPCODE_CATEGORY_MUX) > 0)
    add_mux_controls(device);

  // Initialise input, output, and global controls

  err = init_input_controls(device);
  if (err < 0)
    return err;

  err = init_output_controls(device);
  if (err < 0)
    return err;

  err = init_global_controls(device);
  if (err < 0)
    return err;

  add_server_version_control(device);

  return 0;
}

static int data_type_width(int data_type) {
  if (data_type == DATA_TYPE_UINT8 || data_type == DATA_TYPE_INT8)
    return 1;
  if (data_type == DATA_TYPE_UINT16 || data_type == DATA_TYPE_INT16)
    return 2;
  return 4;
}

struct data_span {
  int lo;
  int hi;
};

static int add_span(struct data_span **spans, int *n, int *cap, int lo, int hi) {
  if (*n == *cap) {
    int new_cap = *cap ? *cap * 2 : 32;
    struct data_span *p = realloc(*spans, new_cap * sizeof(**spans));

    if (!p)
      return -ENOMEM;
    *spans = p;
    *cap = new_cap;
  }
  (*spans)[*n].lo = lo;
  (*spans)[*n].hi = hi;
  (*n)++;
  return 0;
}

/* Add the bytes of the data space a control's read touches, as [lo, hi)
 * spans; none for a control that is not read from the data space.
 */
static int control_spans(
  struct fcp_device    *device,
  struct control_props *props,
  struct data_span    **spans,
  int                  *n,
  int                  *cap
) {
  if (props->read_func == read_follow_control) {
    /* its own member, the source, and its output's SW/HW switch */
    struct control_props *sw = follow_switch(device, props);
    int w = data_type_width(props->data_type);
    int src_w = data_type_width(props->follow_src_data_type);
    int lo = props->offset + props->array_index * w;

    if (add_span(spans, n, cap, lo, lo + w) < 0 ||
        add_span(spans, n, cap, props->follow_src_offset,
                 props->follow_src_offset + src_w) < 0)
      return -ENOMEM;
    return sw ? control_spans(device, sw, spans, n, cap) : 0;
  }

  if (props->type == SND_CTL_ELEM_TYPE_BYTES) {
    if (props->read_bytes_func != read_bytes_control)
      return 0;
    return add_span(spans, n, cap, props->offset, props->offset + props->size);
  }

  if (props->read_func == read_bitmap_data_control) {
    int w = data_type_width(props->data_type);

    return add_span(spans, n, cap, props->offset, props->offset + w);
  }

  if (props->read_func != read_data_control)
    return 0;

  if (props->component_count) {
    for (int i = 0; i < props->component_count; i++) {
      int w = data_type_width(props->data_types[i]);
      int lo = props->offsets[i] + props->array_index * w;

      if (add_span(spans, n, cap, lo, lo + w) < 0)
        return -ENOMEM;
    }
    return 0;
  }

  int w = data_type_width(props->data_type);
  int last = props->array_index;

  if (props->select_count) {
    int sw = data_type_width(props->select_data_type);

    if (add_span(spans, n, cap, props->select_offset,
                 props->select_offset + sw) < 0)
      return -ENOMEM;
    last += props->select_stride * (props->select_count - 1);
  }
  return add_span(spans, n, cap,
                  props->offset + props->array_index * w,
                  props->offset + (last + 1) * w);
}

static int span_cmp(const void *a, const void *b) {
  const struct data_span *x = a, *y = b;

  return x->lo < y->lo ? -1 : x->lo > y->lo;
}

/* Bytes between two spans that are read anyway rather than costing another
 * command.
 */
#define SNAPSHOT_GAP 64

/* Read everything the controls a notification marks will read, in as few
 * GET_DATAs as possible (one, when they lie together), so their reads are
 * answered from the snapshot. On any failure the controls simply read the
 * device themselves.
 */
static void snapshot_notified(struct fcp_device *device, uint32_t notification) {
  struct data_span *spans = NULL;
  int n = 0, cap = 0;

  for (int i = 0; i < device->ctrl_mgr.num_controls; i++) {
    struct control_props *props = &device->ctrl_mgr.controls[i];

    if (!(notification & props->notify_client))
      continue;
    if (control_spans(device, props, &spans, &n, &cap) < 0)
      goto out;
  }
  if (!n)
    goto out;

  qsort(spans, n, sizeof(*spans), span_cmp);

  int lo = spans[0].lo, hi = spans[0].hi;

  for (int i = 1; i <= n; i++) {
    if (i < n && spans[i].lo <= hi + SNAPSHOT_GAP) {
      if (spans[i].hi > hi)
        hi = spans[i].hi;
      continue;
    }
    if (fcp_data_snapshot_add(device->hwdep, lo, hi - lo) < 0) {
      fcp_data_snapshot_drop();
      goto out;
    }
    if (i < n) {
      lo = spans[i].lo;
      hi = spans[i].hi;
    }
  }

out:
  free(spans);
}

/* Re-read one control from the device and update ALSA if its value
 * has changed
 */
void device_refresh_control(
  struct fcp_device    *device,
  struct control_props *props
) {
  // Get current ALSA value
  snd_ctl_elem_value_t *alsa_value;
  snd_ctl_elem_id_t *id;
  snd_ctl_elem_value_alloca(&alsa_value);
  snd_ctl_elem_id_alloca(&id);

  snd_ctl_elem_id_set_interface(id, props->interface);
  snd_ctl_elem_id_set_name(id, props->name);
  snd_ctl_elem_value_set_id(alsa_value, id);

  int err = snd_ctl_elem_read(device->ctl, alsa_value);
  if (err < 0) {
    log_error(
      "Failed to read value for control %s: %s",
      props->name,
      snd_strerror(err)
    );
    return;
  }

  bool changed = false;

  if (props->type == SND_CTL_ELEM_TYPE_BYTES) {
    // Handle BYTES controls
    unsigned char *new_buf = calloc(1, props->size);
    if (!new_buf) {
      log_error("Cannot allocate memory for bytes notification");
      return;
    }

    err = props->read_bytes_func(device, props, new_buf, props->size);
    if (err < 0) {
      log_error(
        "Cannot get data for control %s: %s",
        props->name,
        snd_strerror(err)
      );
      free(new_buf);
      return;
    }

    const unsigned char *old_buf = snd_ctl_elem_value_get_bytes(alsa_value);
    if (memcmp(old_buf, new_buf, props->size) != 0) {
      changed = true;
      snd_ctl_elem_set_bytes(alsa_value, new_buf, props->size);
      log_debug("Control %s bytes changed at device", props->name);

      // Update stored value
      memcpy(props->bytes_value, new_buf, props->size);
    }

    free(new_buf);

  } else {
    // Handle INTEGER, BOOLEAN, ENUMERATED controls
    int count = props->component_count ? props->component_count : 1;
    int values[count];

    err = props->read_func(device, props, values);
    if (err < 0) {
      log_error(
        "Cannot get data for control %s: %s",
        props->name,
        snd_strerror(err)
      );
      return;
    }

    for (int j = 0; j < count; j++) {
      // Detect device-side changes by comparing against the cached
      // value; the ALSA control value may reflect a client write
      // that has not been serviced yet, so it cannot distinguish a
      // device-side change from an in-flight client write
      int old_value = props->component_count
        ? snd_ctl_elem_value_get_integer(alsa_value, j)
        : props->value;

      if (values[j] != old_value) {
        changed = true;
        snd_ctl_elem_value_set_integer(alsa_value, j, values[j]);

        if (!props->component_count)
          props->value = values[j];

        log_debug(
          "Control %s value changed at device from %d to %d",
          props->name,
          old_value,
          values[j]
        );
      }
    }
  }

  if (!changed)
    return;

  // Update if changed
  err = snd_ctl_elem_write(device->ctl, alsa_value);
  if (err < 0) {
    if (props->type == SND_CTL_ELEM_TYPE_BYTES) {
      log_error(
        "Failed to set value for %s: %s",
        props->name,
        snd_strerror(err)
      );
    } else {
      log_error(
        "Failed to set value %d for %s (%d..%d): %s",
        snd_ctl_elem_value_get_integer(alsa_value, 0),
        props->name,
        props->min,
        props->max,
        snd_strerror(err)
      );
    }
  }
}

void device_handle_notification(struct fcp_device *device, uint32_t notification) {

  log_debug("Notification: 0x%08x", notification);

  snapshot_notified(device, notification);

  // Check each control to see if it needs updating
  for (int i = 0; i < device->ctrl_mgr.num_controls; i++) {
    struct control_props *props = &device->ctrl_mgr.controls[i];

    if (notification & props->notify_client)
      device_refresh_control(device, props);
  }

  // Outputs following the knob into their gains
  follow_sync(device, notification);

  // A rate change raises a sync event: re-map the meters if the speed
  // band moved
  if (notification & SYNC_NOTIFY)
    meter_check_rate(device);

  fcp_data_snapshot_drop();
}

int device_handle_control_change(
  struct fcp_device          *device,
  const snd_ctl_elem_id_t    *control_id,
  const snd_ctl_elem_value_t *new_value
) {
  const char *name = snd_ctl_elem_id_get_name(control_id);
  struct control_props *props = find_control(device, name);

  if (!props)
    return 0;  // Not one of our controls

  // Ignore read-only controls
  if (props->read_only)
    return 0;

  int err;

  if (props->type == SND_CTL_ELEM_TYPE_BYTES) {
    // Handle BYTES controls
    if (!props->write_bytes_func) {
      log_error("Control %s has no write function", props->name);
      return 0;
    }

    const unsigned char *new_buf = snd_ctl_elem_value_get_bytes(new_value);

    // Check if the data has actually changed
    if (memcmp(props->bytes_value, new_buf, props->size) == 0) {
      return 0;  // No change
    }

    log_debug("Control %s bytes changed at ALSA", props->name);

    err = props->write_bytes_func(device, props, new_buf, props->size);
    if (err < 0) {
      log_error(
        "Cannot write data for control %s: %s",
        props->name,
        snd_strerror(err)
      );
      return err;
    }

    // Update stored value after successful write
    memcpy(props->bytes_value, new_buf, props->size);

  } else {
    // Handle INTEGER, BOOLEAN, ENUMERATED controls
    int new_val = snd_ctl_elem_value_get_integer(new_value, 0);

    if (new_val == props->value)
      return 0;  // No change

    log_debug(
      "Control %s value changed at ALSA from %d to %d",
      props->name,
      props->value,
      new_val
    );

    if (!props->write_func) {
      log_error("Control %s has no write function", props->name);
      return 0;
    }

    // Update value and notify device
    props->value = new_val;
    err = props->write_func(device, props, new_val);
    if (err < 0) {
      log_error(
        "Cannot write data for control %s: %s",
        props->name,
        snd_strerror(err)
      );
      return err;
    }

    // Nothing written (a follower set to HW put its value back)
    if (err == WRITE_PUT_BACK)
      return 0;
  }

  if (props->notify_device && err != WRITE_COMMITTED) {
    err = fcp_data_notify(device->hwdep, props->notify_device);
    if (err < 0) {
      log_error("Cannot notify device: %s", snd_strerror(err));
      return err;
    }
  }

  // Controls following this one, as an output's SW/HW switch or as
  // the member they show (the device raises no notification for a
  // write by the host)
  follow_control_written(device, props);

  device_schedule_save(device);

  return 0;
}

void device_get_fds(struct fcp_device *device, int *ctl_fd, int *hwdep_fd) {
  *ctl_fd = device->ctl_fd;
  *hwdep_fd = device->hwdep_fd;
}

// Locate the ALSA map for a device (see find_data_file()). The map key
// is the device's USB product id, or the map stem of a device that has
// no USB id (see device_init()). Returns the readable path, which the
// caller frees, or NULL.
static char *find_alsa_map(const char *map_key) {
  char *filename, *path;

  if (asprintf(&filename, "fcp-alsa-map-%s.json", map_key) < 0) {
    log_error("Cannot allocate memory for filename");
    return NULL;
  }
  path = find_data_file(filename);
  free(filename);
  return path;
}

// An ALSA map means this server knows the device. kernel_support, when
// the map names it, receives the kernel versions whose FCP driver
// handles it, for the caller to free.
bool device_pid_supported(uint16_t usb_pid, char **kernel_support) {
  char *map_key;

  *kernel_support = NULL;

  if (asprintf(&map_key, "%04x", usb_pid) < 0) {
    log_error("Cannot allocate memory for map key");
    return false;
  }

  char *path = find_alsa_map(map_key);
  free(map_key);

  if (!path)
    return false;

  json_object *fam = json_object_from_file(path);
  free(path);

  if (fam) {
    json_object *versions;

    if (json_object_object_get_ex(fam, "kernel-support", &versions))
      *kernel_support = strdup(json_object_get_string(versions));

    json_object_put(fam);
  }

  return true;
}

int device_load_config(struct fcp_device *device) {
  int err;

  // Read device map
  err = fcp_devmap_read_json(device);
  if (err < 0) {
    log_error("Cannot read device map: %s", snd_strerror(err));
    return err;
  }

  // Read FCP ALSA map
  char *path = find_alsa_map(device->map_key);
  if (!path) {
    log_error("Cannot find FCP ALSA map for %s", device->map_key);
    return -ENOENT;
  }

  device->fam = json_object_from_file(path);
  if (!device->fam) {
    log_error(
      "Cannot read FCP ALSA map %s: %s",
      path,
      json_util_get_last_err()
    );
    free(path);
    return -ENOENT;
  }

  log_info("Loaded FCP ALSA map from %s", path);
  free(path);

  struct json_object *save_command;
  if (json_object_object_get_ex(device->fam, "flash-save-command", &save_command))
    device->save_command = json_object_get_int(save_command);
  device->save_due = 0;

  return 0;
}

/* Settings are stored in flash on a delay after the last change a
 * client makes, so that a fader drag costs one save, as Focusrite's
 * own programs do (a save 2-3 s after the last change). Writes the
 * server makes itself (an output following the knob, startup) do not
 * schedule one: neither do theirs.
 */
#define SAVE_DELAY_MS 2000

static long long now_ms(void) {
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void device_schedule_save(struct fcp_device *device) {
  if (device->save_command)
    device->save_due = now_ms() + SAVE_DELAY_MS;
}

/* ms until a scheduled save is due (0 if overdue), or -1 if none is */
int device_save_wait_ms(struct fcp_device *device) {
  if (!device->save_due)
    return -1;

  long long left = device->save_due - now_ms();
  return left > 0 ? (int)left : 0;
}

void device_save_if_due(struct fcp_device *device) {
  if (device_save_wait_ms(device) != 0)
    return;

  device->save_due = 0;
  log_debug("Saving settings (DATA_CMD %d)", device->save_command);

  int err = fcp_data_notify(device->hwdep, device->save_command);
  if (err < 0)
    log_error("Cannot save settings: %s", snd_strerror(err));
}
