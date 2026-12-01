// Minimal virtual keyboard for a *nested* Wayland compositor: types text and
// presses key chords.
//
// Why this exists rather than calling wtype
// -----------------------------------------
// wtype connects, uploads a keymap, types, and disconnects on every
// invocation, and it switches keymaps mid-string when a character needs one.
// Against a nested compositor that cost 2.8 seconds per character and hung
// outright past about twenty characters, and the harness's timeout then killed
// it mid-string. The result was silent truncation: a 35-character commit
// message arrived as 17 characters with no error anywhere, which is the worst
// possible failure for a verification tool - it looks exactly like an
// application bug. It cost one false defect report before it was caught.
//
// wtype is also wrong for chords. Its keymap is built from nothing: the first
// keysym it is asked for gets evdev keycode 1, the second keycode 2, and so on,
// each on a one-level key. So `wtype -k 1` sends keycode 1, which is where a
// real keyboard has Escape, and every chord the harness pressed arrived on that
// one key. A client that reads the keysym saw the right key; one that reads the
// physical key - a browser's KeyboardEvent.code, winit's PhysicalKey, SDL's
// scancodes, any layout-independent shortcut - saw Escape. And with one level
// per key, ctrl+shift+1 arrived as keysym `1` with shift unconsumed, a
// combination no keyboard can produce: a real one says `exclam`.
//
// So this behaves like a real US keyboard instead. It compiles the standard
// US keymap, sends each key on the keycode that keymap gives it, and presses
// modifiers as keys of their own, deriving the modifier state from them with
// xkbcommon exactly as a compositor does for a hardware keyboard. Characters
// the US layout cannot produce are bound to keys it leaves empty or uses only
// for media keys, in the same keymap, so non-US text still arrives as the
// characters asked for.
//
// One keymap is uploaded per run, and every key goes over one connection, so a
// string costs one round trip plus a few milliseconds per key. It injects into
// whatever WAYLAND_DISPLAY names, which the harness always points at the nested
// instance, so the host's real keyboard is never touched.

// memfd_create is a GNU extension; the keymap has to be handed over as a file
// descriptor and an anonymous one needs no path to collide with.
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "virtual-keyboard-unstable-v1-client-protocol.h"

// Wayland carries evdev keycodes; xkb keycodes are the same numbers offset by
// eight, and the difference is a silent off-by-one-row bug if forgotten.
#define EVDEV_OFFSET 8

// Long enough for a client to process each key, short enough that a commit
// message is typed in well under a second.
#define DEFAULT_KEY_DELAY_MS 4

// X11 keycodes stop at 255, and an Xwayland client cannot see a key above it,
// so the keys borrowed for extra characters are taken from below.
#define MAX_X11_KEYCODE 255

// Keys pressed together in one chord.
#define MAX_CHORD_KEYS 8

// Set by -q, for text that must not be repeated, such as a password: errors
// then count what is wrong with the text instead of quoting it.
static int quiet = 0;

static struct wl_seat *seat = NULL;
static struct zwp_virtual_keyboard_manager_v1 *manager = NULL;

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version) {
  (void)data;
  (void)version;
  if (!strcmp(interface, wl_seat_interface.name)) {
    seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
  } else if (!strcmp(interface, zwp_virtual_keyboard_manager_v1_interface.name)) {
    manager = wl_registry_bind(registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
  }
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static uint32_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void pause_ms(unsigned ms) {
  if (ms) {
    struct timespec pause = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
    nanosleep(&pause, NULL);
  }
}

// What has to be pressed, in order. Typed text is one unit per character and
// keeps shift held across a run of capitals, as a typist would; a chord is one
// unit whose keys are all held until the last is released.
struct unit {
  xkb_keysym_t syms[MAX_CHORD_KEYS];
  size_t count;
  int is_chord;
  const char *source;  // the chord as written, for error messages
};

// Where a keysym lives in the keymap: which key produces it, and the modifiers
// - shift, NumLock, both or neither - that reach it on that key.
struct key_site {
  xkb_keycode_t keycode;
  xkb_mod_mask_t mods;
  int found;
};

struct injector {
  struct wl_display *display;
  struct zwp_virtual_keyboard_v1 *keyboard;
  struct xkb_context *context;
  unsigned delay_ms;

  // The plain US keymap: what every keycode means unless borrowed.
  struct xkb_keymap *base;
  char *base_text;
  // Keys free to carry a character the US layout lacks: empty ones, then
  // media keys this run does not press.
  xkb_keycode_t spare[MAX_X11_KEYCODE];
  size_t spare_count;

  // The keymap the compositor holds now, and the keyboard's state in it.
  struct xkb_keymap *keymap;
  struct xkb_state *state;
  xkb_mod_mask_t shift_mask;
  xkb_keycode_t shift_key;
  xkb_mod_mask_t numlock_mask;
  xkb_keycode_t numlock_key;
  uint32_t sent_mods[4];
  int shift_held;
};

// Finds the key that produces a keysym and the modifiers that reach it there.
// Keys are tried in keycode order, each from its plain level up, which puts the
// main block first: `(` is found as shift+9 rather than unshifted on the
// keypad's paren key, and `<` as shift+comma rather than on the ISO key US
// keyboards lack. Only levels that `reachable` modifiers lead to count, so one
// that needs AltGr is skipped rather than typed wrongly. Keys above the X11
// range are passed over too - the US keymap keeps EuroSign up there - so such a
// symbol is lent a spare key an Xwayland client can see.
static struct key_site locate(struct xkb_keymap *keymap, xkb_mod_mask_t reachable,
                              xkb_keysym_t target) {
  struct key_site site = {0, 0, 0};
  xkb_keycode_t min = xkb_keymap_min_keycode(keymap);
  xkb_keycode_t max = xkb_keymap_max_keycode(keymap);
  if (max > MAX_X11_KEYCODE) {
    max = MAX_X11_KEYCODE;
  }
  for (xkb_keycode_t code = min; code <= max; code++) {
    if (xkb_keymap_num_layouts_for_key(keymap, code) == 0) {
      continue;
    }
    xkb_level_index_t levels = xkb_keymap_num_levels_for_key(keymap, code, 0);
    for (xkb_level_index_t level = 0; level < levels; level++) {
      const xkb_keysym_t *syms = NULL;
      int count = xkb_keymap_key_get_syms_by_level(keymap, code, 0, level, &syms);
      if (count != 1 || syms[0] != target) {
        continue;
      }
      xkb_mod_mask_t masks[16];
      size_t mask_count = xkb_keymap_key_get_mods_for_level(keymap, code, 0, level, masks, 16);
      for (size_t i = 0; i < mask_count; i++) {
        if ((masks[i] & ~reachable) == 0 &&
            (!site.found || __builtin_popcount(masks[i]) < __builtin_popcount(site.mods))) {
          site.keycode = code;
          site.mods = masks[i];
          site.found = 1;
        }
      }
      if (site.found) {
        return site;
      }
    }
  }
  return site;
}

static int keymap_fd(const char *text, size_t *size_out) {
  size_t size = strlen(text) + 1;
  int fd = memfd_create("vkbd-keymap", MFD_CLOEXEC);
  if (fd < 0) {
    return -1;
  }
  if (ftruncate(fd, (off_t)size) < 0) {
    close(fd);
    return -1;
  }
  void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED) {
    close(fd);
    return -1;
  }
  memcpy(map, text, size);
  munmap(map, size);
  *size_out = size;
  return fd;
}

// The US keymap with `count` extra keysyms bound to the first spare keys.
//
// xkbcommon has no call for adding a key to a compiled keymap, so the extra
// keys are written into its own serialisation, at the end of the symbols
// section, and the result is compiled again. The serialisation is xkbcommon's
// and its shape is fixed, but the result is still checked key by key, so a
// change in it fails loudly instead of typing the wrong character.
static struct xkb_keymap *extended_keymap(struct injector *in, const xkb_keysym_t *extras,
                                          size_t count, char **text_out) {
  if (count == 0) {
    *text_out = strdup(in->base_text);
    return *text_out ? xkb_keymap_ref(in->base) : NULL;
  }
  // The text ends "...xkb_symbols ... {\n...\n};\n\n};\n": the last brace closes
  // the keymap and the one before it the symbols section.
  const char *symbols = strstr(in->base_text, "xkb_symbols");
  const char *keymap_end = strrchr(in->base_text, '}');
  const char *symbols_end = NULL;
  for (const char *p = keymap_end; symbols && p && --p > symbols;) {
    if (*p == '}') {
      symbols_end = p;
      break;
    }
  }
  if (!symbols_end) {
    fprintf(stderr, "vkbd: cannot find the symbols section of the keymap\n");
    return NULL;
  }

  size_t head = (size_t)(symbols_end - in->base_text);
  size_t room = strlen(in->base_text) + count * 160 + 1;
  char *text = malloc(room);
  if (!text) {
    fprintf(stderr, "vkbd: out of memory\n");
    return NULL;
  }
  memcpy(text, in->base_text, head);
  size_t used = head;
  for (size_t i = 0; i < count; i++) {
    char sym_name[64];
    const char *key_name = xkb_keymap_key_get_name(in->base, in->spare[i]);
    int written = -1;
    if (xkb_keysym_get_name(extras[i], sym_name, sizeof(sym_name)) >= 0) {
      written = snprintf(text + used, room - used, "\tkey <%s> { [ %s ] };\n", key_name, sym_name);
    }
    if (written < 0 || (size_t)written >= room - used) {
      fprintf(stderr, "vkbd: cannot write keysym 0x%x into the keymap\n", extras[i]);
      free(text);
      return NULL;
    }
    used += (size_t)written;
  }
  snprintf(text + used, room - used, "%s", symbols_end);

  struct xkb_keymap *keymap =
      xkb_keymap_new_from_string(in->context, text, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
  for (size_t i = 0; keymap && i < count; i++) {
    const xkb_keysym_t *syms = NULL;
    if (xkb_keymap_key_get_syms_by_level(keymap, in->spare[i], 0, 0, &syms) != 1 ||
        syms[0] != extras[i]) {
      xkb_keymap_unref(keymap);
      keymap = NULL;
    }
  }
  if (!keymap) {
    fprintf(stderr, "vkbd: cannot bind extra characters into the keymap\n");
    free(text);
    return NULL;
  }
  *text_out = text;
  return keymap;
}

// Waits for the compositor to have handled everything sent so far. A protocol
// error - a keymap refused, say - is reported here and nowhere else, and
// ignoring it would let a run that typed nothing exit as a success.
static int sync_display(struct injector *in) {
  if (wl_display_roundtrip(in->display) < 0) {
    int error = wl_display_get_error(in->display);
    fprintf(stderr, "vkbd: the compositor dropped the connection%s%s\n", error ? ": " : "",
            error ? strerror(error) : "");
    return -1;
  }
  return 0;
}

static void send_key(struct injector *in, xkb_keycode_t code, enum xkb_key_direction direction) {
  zwp_virtual_keyboard_v1_key(in->keyboard, now_ms(), code - EVDEV_OFFSET,
                              direction == XKB_KEY_DOWN ? WL_KEYBOARD_KEY_STATE_PRESSED
                                                        : WL_KEYBOARD_KEY_STATE_RELEASED);
  // A compositor updates the modifier state from each key a hardware keyboard
  // sends and tells the client afterwards. A virtual keyboard's keys are passed
  // on untouched, so the same bookkeeping is done here.
  xkb_state_update_key(in->state, code, direction);
  uint32_t mods[4] = {
      xkb_state_serialize_mods(in->state, XKB_STATE_MODS_DEPRESSED),
      xkb_state_serialize_mods(in->state, XKB_STATE_MODS_LATCHED),
      xkb_state_serialize_mods(in->state, XKB_STATE_MODS_LOCKED),
      xkb_state_serialize_layout(in->state, XKB_STATE_LAYOUT_EFFECTIVE),
  };
  if (memcmp(mods, in->sent_mods, sizeof(mods))) {
    zwp_virtual_keyboard_v1_modifiers(in->keyboard, mods[0], mods[1], mods[2], mods[3]);
    memcpy(in->sent_mods, mods, sizeof(mods));
  }
}

static int use_keymap(struct injector *in, const xkb_keysym_t *extras, size_t count) {
  char *text = NULL;
  struct xkb_keymap *keymap = extended_keymap(in, extras, count, &text);
  if (!keymap) {
    return -1;
  }
  size_t size = 0;
  int fd = keymap_fd(text, &size);
  free(text);
  if (fd < 0) {
    fprintf(stderr, "vkbd: cannot publish the keymap: %s\n", strerror(errno));
    xkb_keymap_unref(keymap);
    return -1;
  }
  zwp_virtual_keyboard_v1_keymap(in->keyboard, XKB_KEYMAP_FORMAT_TEXT_V1, fd, (uint32_t)size);
  close(fd);

  if (in->state) {
    xkb_state_unref(in->state);
  }
  if (in->keymap) {
    xkb_keymap_unref(in->keymap);
  }
  in->keymap = keymap;
  in->state = xkb_state_new(keymap);
  if (!in->state) {
    fprintf(stderr, "vkbd: no xkb state\n");
    return -1;
  }
  // A fresh keyboard holds nothing down and has no lock on. Saying so also
  // clears whatever an earlier injector left held if it was killed mid-chord,
  // and it means a Caps Lock pressed in one command is off in the next.
  zwp_virtual_keyboard_v1_modifiers(in->keyboard, 0, 0, 0, 0);
  memset(in->sent_mods, 0, sizeof(in->sent_mods));
  in->shift_held = 0;
  // The keymap must be in the compositor's hands before any key refers to it.
  return sync_display(in);
}

static struct key_site find(struct injector *in, struct xkb_keymap *keymap, xkb_keysym_t sym) {
  return locate(keymap, in->shift_mask | in->numlock_mask, sym);
}

static int in_base(struct injector *in, xkb_keysym_t sym) {
  return find(in, in->base, sym).found;
}

// Collects the extra keysyms units [first, last) need beyond the US layout,
// stopping before the first unit that would not fit in the spare keys.
// Returns the end of the run that fits.
static size_t plan_run(struct injector *in, const struct unit *units, size_t first, size_t total,
                       xkb_keysym_t *extras, size_t *extra_count) {
  *extra_count = 0;
  size_t index = first;
  for (; index < total; index++) {
    size_t added = 0;
    xkb_keysym_t pending[MAX_CHORD_KEYS];
    for (size_t k = 0; k < units[index].count; k++) {
      xkb_keysym_t sym = units[index].syms[k];
      int known = in_base(in, sym);
      for (size_t e = 0; !known && e < *extra_count + added; e++) {
        known = (e < *extra_count ? extras[e] : pending[e - *extra_count]) == sym;
      }
      if (!known) {
        pending[added++] = sym;
      }
    }
    if (*extra_count + added > in->spare_count) {
      break;
    }
    memcpy(extras + *extra_count, pending, added * sizeof(*pending));
    *extra_count += added;
  }
  return index;
}

static void settle(struct injector *in) {
  wl_display_flush(in->display);
  pause_ms(in->delay_ms);
}

static void set_shift(struct injector *in, int wanted) {
  if (wanted != in->shift_held) {
    send_key(in, in->shift_key, wanted ? XKB_KEY_DOWN : XKB_KEY_UP);
    in->shift_held = wanted;
  }
}

static int numlock_on(struct injector *in) {
  return (xkb_state_serialize_mods(in->state, XKB_STATE_MODS_LOCKED) & in->numlock_mask) != 0;
}

// NumLock is a lock, so it is set by tapping its key, as a person would.
static void tap_numlock(struct injector *in) {
  send_key(in, in->numlock_key, XKB_KEY_DOWN);
  send_key(in, in->numlock_key, XKB_KEY_UP);
  settle(in);
}

static int press_unit(struct injector *in, const struct unit *unit) {
  struct key_site sites[MAX_CHORD_KEYS];
  for (size_t k = 0; k < unit->count; k++) {
    sites[k] = find(in, in->keymap, unit->syms[k]);
    if (!sites[k].found) {
      // Unreachable while the keymap is planned and checked as it is, but a
      // key sent as keycode 0 - 8 would be anyone's guess.
      fprintf(stderr, "vkbd: the keymap lost keysym 0x%x\n", unit->syms[k]);
      return -1;
    }
  }
  // Keypad digits need NumLock, and it is put back as found afterwards.
  int toggled_numlock = 0;
  for (size_t k = 0; k < unit->count && !toggled_numlock; k++) {
    if ((sites[k].mods & in->numlock_mask) && !numlock_on(in)) {
      tap_numlock(in);
      toggled_numlock = 1;
    }
  }

  if (!unit->is_chord) {
    set_shift(in, (sites[0].mods & in->shift_mask) != 0);
    send_key(in, sites[0].keycode, XKB_KEY_DOWN);
    send_key(in, sites[0].keycode, XKB_KEY_UP);
    settle(in);
  } else {
    // A key that is shifted on the keyboard is pressed with shift, as a person
    // would: ctrl+exclam is ctrl+shift+1, and the client sees exactly that.
    xkb_keycode_t held[MAX_CHORD_KEYS + 1];
    size_t held_count = 0;
    for (size_t k = 0; k < unit->count; k++) {
      xkb_keycode_t wanted[2] = {in->shift_key, sites[k].keycode};
      for (size_t w = (sites[k].mods & in->shift_mask) ? 0 : 1; w < 2; w++) {
        int already = 0;
        for (size_t h = 0; h < held_count; h++) {
          already |= held[h] == wanted[w];
        }
        if (!already) {
          send_key(in, wanted[w], XKB_KEY_DOWN);
          held[held_count++] = wanted[w];
          settle(in);
        }
      }
    }
    while (held_count) {
      send_key(in, held[--held_count], XKB_KEY_UP);
      settle(in);
    }
  }

  if (toggled_numlock) {
    set_shift(in, 0);
    tap_numlock(in);
  }
  return 0;
}

// Decodes one UTF-8 sequence, returning the codepoint and advancing the cursor,
// or returning -1 for bytes that are not UTF-8.
static int64_t next_codepoint(const unsigned char **cursor) {
  const unsigned char *p = *cursor;
  unsigned char lead = *p;
  int extra;
  uint32_t value;
  if (lead < 0x80) {
    *cursor = p + 1;
    return lead;
  } else if ((lead & 0xe0) == 0xc0) {
    extra = 1;
    value = lead & 0x1f;
  } else if ((lead & 0xf0) == 0xe0) {
    extra = 2;
    value = lead & 0x0f;
  } else if ((lead & 0xf8) == 0xf0) {
    extra = 3;
    value = lead & 0x07;
  } else {
    return -1;
  }
  for (int i = 1; i <= extra; i++) {
    if ((p[i] & 0xc0) != 0x80) {
      return -1;
    }
    value = (value << 6) | (uint32_t)(p[i] & 0x3f);
  }
  static const uint32_t shortest[] = {0, 0x80, 0x800, 0x10000};
  if (value < shortest[extra] || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) {
    return -1;
  }
  *cursor = p + extra + 1;
  return value;
}

static xkb_keysym_t codepoint_keysym(uint32_t codepoint) {
  // A newline is typed by pressing Enter. xkbcommon would otherwise answer
  // Linefeed, a key no keyboard has and most widgets ignore.
  if (codepoint == '\n') {
    return XKB_KEY_Return;
  }
  // Other control characters are not text. Typing them would mean guessing a
  // key - backspace for \b, Escape for \x1b - or sending a keysym no widget
  // reads, so they are refused; `key` presses those keys by name.
  if ((codepoint < 0x20 && codepoint != '\t' && codepoint != '\r') ||
      (codepoint >= 0x7f && codepoint <= 0x9f)) {
    return XKB_KEY_NoSymbol;
  }
  return xkb_utf32_to_keysym(codepoint);
}

// Short names for keys whose keysym names are long or unguessable. Modifiers
// name their left-hand key, which is the one a person reaches for.
static const struct {
  const char *alias;
  const char *keysym;
} ALIASES[] = {
    {"ctrl", "Control_L"},   {"control", "Control_L"}, {"shift", "Shift_L"},
    {"alt", "Alt_L"},        {"super", "Super_L"},     {"logo", "Super_L"},
    {"win", "Super_L"},      {"altgr", "ISO_Level3_Shift"},
    {"capslock", "Caps_Lock"}, {"enter", "Return"},    {"esc", "Escape"},
    {"pageup", "Prior"},     {"pgup", "Prior"},        {"pagedown", "Next"},
    {"pgdn", "Next"},        {"del", "Delete"},        {"ins", "Insert"},
};

// A key in a chord: an alias, an exact keysym name such as `F5` or `exclam`,
// a single character such as `!` or `é`, or a keysym name in any case. A
// letter names its key, as on a keycap, so `ctrl+S` is `ctrl+s`, the way
// shortcuts are written; a capital takes an explicit shift.
static xkb_keysym_t chord_keysym(const char *name) {
  for (size_t i = 0; i < sizeof(ALIASES) / sizeof(*ALIASES); i++) {
    if (!strcasecmp(name, ALIASES[i].alias)) {
      return xkb_keysym_from_name(ALIASES[i].keysym, XKB_KEYSYM_NO_FLAGS);
    }
  }
  if (name[0] >= 'A' && name[0] <= 'Z' && name[1] == '\0') {
    return XKB_KEY_a + (xkb_keysym_t)(name[0] - 'A');
  }
  xkb_keysym_t sym = xkb_keysym_from_name(name, XKB_KEYSYM_NO_FLAGS);
  if (sym == XKB_KEY_NoSymbol) {
    const unsigned char *cursor = (const unsigned char *)name;
    int64_t codepoint = next_codepoint(&cursor);
    sym = codepoint > 0 && *cursor == '\0'
              ? codepoint_keysym((uint32_t)codepoint)
              : xkb_keysym_from_name(name, XKB_KEYSYM_CASE_INSENSITIVE);
  }
  // VoidSymbol names the absence of a key; there is nothing to press.
  return sym == XKB_KEY_VoidSymbol ? XKB_KEY_NoSymbol : sym;
}

// Splits `ctrl+shift+1` into its keys. The plus key itself is written last
// with its own separator, `ctrl++`, or by name, `ctrl+plus`.
static int parse_chord(const char *chord, struct unit *unit) {
  char buffer[256];
  if (snprintf(buffer, sizeof(buffer), "%s", chord) >= (int)sizeof(buffer)) {
    fprintf(stderr, "vkbd: chord too long: %s\n", chord);
    return -1;
  }
  unit->count = 0;
  unit->is_chord = 1;
  unit->source = chord;

  size_t length = strlen(buffer);
  int plus_key = 0;
  if (length && buffer[length - 1] == '+') {
    if (length == 1) {
      buffer[0] = '\0';
    } else if (length == 2) {
      fprintf(stderr, "vkbd: chord ++ has an empty key\n");
      return -1;
    } else if (buffer[length - 2] == '+') {
      buffer[length - 2] = '\0';
    } else {
      fprintf(stderr, "vkbd: chord %s ends in '+'; for the plus key write %s+ or %splus\n", chord,
              chord, chord);
      return -1;
    }
    plus_key = 1;
  }

  char *rest = *buffer ? buffer : NULL;
  for (char *part; (part = strsep(&rest, "+"));) {
    if (!*part) {
      fprintf(stderr, "vkbd: chord %s has an empty key\n", chord);
      return -1;
    }
    if (unit->count == MAX_CHORD_KEYS) {
      fprintf(stderr, "vkbd: chord %s has more than %d keys\n", chord, MAX_CHORD_KEYS);
      return -1;
    }
    xkb_keysym_t sym = chord_keysym(part);
    if (sym == XKB_KEY_NoSymbol) {
      fprintf(stderr, "vkbd: unknown key %s in chord %s\n", part, chord);
      return -1;
    }
    unit->syms[unit->count++] = sym;
  }
  if (plus_key) {
    if (unit->count == MAX_CHORD_KEYS) {
      fprintf(stderr, "vkbd: chord %s has more than %d keys\n", chord, MAX_CHORD_KEYS);
      return -1;
    }
    unit->syms[unit->count++] = XKB_KEY_plus;
  }
  if (unit->count == 0) {
    fprintf(stderr, "vkbd: empty chord\n");
    return -1;
  }
  return 0;
}

static int parse_text(const char *text, struct unit **units_out, size_t *count_out) {
  size_t room = strlen(text);
  struct unit *units = calloc(room ? room : 1, sizeof(*units));
  if (!units) {
    return -1;
  }
  size_t count = 0;
  int bad = 0;
  const unsigned char *cursor = (const unsigned char *)text;
  while (*cursor) {
    size_t offset = (size_t)(cursor - (const unsigned char *)text);
    int64_t codepoint = next_codepoint(&cursor);
    if (codepoint < 0) {
      if (!quiet) {
        fprintf(stderr, "vkbd: byte %zu of the text is not UTF-8\n", offset);
      }
      // The rest of the broken sequence is the same one bad character.
      do {
        cursor++;
      } while ((*cursor & 0xc0) == 0x80);
      bad++;
      continue;
    }
    // CRLF is one line ending, so one Enter.
    if (codepoint == '\r' && *cursor == '\n') {
      continue;
    }
    xkb_keysym_t sym = codepoint_keysym((uint32_t)codepoint);
    if (sym == XKB_KEY_NoSymbol) {
      if (!quiet) {
        fprintf(stderr, "vkbd: no keysym produces U+%04X\n", (unsigned)codepoint);
      }
      bad++;
      continue;
    }
    units[count].syms[0] = sym;
    units[count].count = 1;
    count++;
  }
  if (bad) {
    // Nothing is typed when any of it cannot be, so a failure never leaves
    // half a string behind looking like the application's doing.
    fprintf(stderr, "vkbd: %d character(s) cannot be typed; typed nothing\n", bad);
    free(units);
    return -1;
  }
  *units_out = units;
  *count_out = count;
  return 0;
}

// "-" reads the text from stdin, which keeps secrets out of the process list.
// A NUL would end the text early and type only what came before it, and a read
// error would type part of it, so both refuse the whole text instead.
static char *read_stdin_text(void) {
  size_t cap = 256, len = 0;
  char *buf = malloc(cap);
  if (!buf) {
    return NULL;
  }
  size_t got;
  while ((got = fread(buf + len, 1, cap - len - 1, stdin)) > 0) {
    len += got;
    if (len + 1 == cap) {
      char *grown = realloc(buf, cap * 2);
      if (!grown) {
        free(buf);
        return NULL;
      }
      buf = grown;
      cap *= 2;
    }
  }
  if (ferror(stdin)) {
    fprintf(stderr, "vkbd: cannot read the text from stdin\n");
    free(buf);
    return NULL;
  }
  buf[len] = '\0';
  if (strlen(buf) != len) {
    fprintf(stderr, "vkbd: the text on stdin contains a NUL byte\n");
    free(buf);
    return NULL;
  }
  return buf;
}

// Keys an application reading physical codes might act on beyond the page:
// power, sleep and session keys, brightness and radio switches. Never lent.
static int session_key(xkb_keysym_t sym) {
  static const xkb_keysym_t keys[] = {
      XKB_KEY_XF86MonBrightnessUp, XKB_KEY_XF86MonBrightnessDown, XKB_KEY_XF86KbdLightOnOff,
      XKB_KEY_XF86KbdBrightnessUp, XKB_KEY_XF86KbdBrightnessDown, XKB_KEY_XF86Standby,
      XKB_KEY_XF86PowerDown, XKB_KEY_XF86PowerOff, XKB_KEY_XF86WakeUp, XKB_KEY_XF86Eject,
      XKB_KEY_XF86ScreenSaver, XKB_KEY_XF86Sleep, XKB_KEY_XF86LogOff, XKB_KEY_XF86Suspend,
      XKB_KEY_XF86Hibernate, XKB_KEY_XF86TouchpadToggle, XKB_KEY_XF86RFKill,
      XKB_KEY_XF86Display, XKB_KEY_XF86Battery, XKB_KEY_XF86WLAN, XKB_KEY_XF86Bluetooth,
  };
  for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
    if (sym == keys[i]) {
      return 1;
    }
  }
  return 0;
}

// Whether every keysym on a key is a media or launcher key or F13 and above,
// and none of them is one that `units` presses.
static int borrowable(struct xkb_keymap *keymap, xkb_keycode_t code, const struct unit *units,
                      size_t unit_count) {
  int any = 0;
  xkb_layout_index_t layouts = xkb_keymap_num_layouts_for_key(keymap, code);
  for (xkb_layout_index_t layout = 0; layout < layouts; layout++) {
    xkb_level_index_t levels = xkb_keymap_num_levels_for_key(keymap, code, layout);
    for (xkb_level_index_t level = 0; level < levels; level++) {
      const xkb_keysym_t *syms = NULL;
      int count = xkb_keymap_key_get_syms_by_level(keymap, code, layout, level, &syms);
      for (int i = 0; i < count; i++) {
        xkb_keysym_t sym = syms[i];
        if (!((sym >= 0x1008ff00 && sym <= 0x1008ffff) || (sym >= XKB_KEY_F13 && sym <= XKB_KEY_F35)) ||
            session_key(sym)) {
          return 0;
        }
        for (size_t u = 0; u < unit_count; u++) {
          for (size_t k = 0; k < units[u].count; k++) {
            if (units[u].syms[k] == sym) {
              return 0;
            }
          }
        }
        any = 1;
      }
    }
  }
  return any;
}

static int usage(void) {
  fprintf(stderr,
          "usage: vkbd [-d MS] [-q] [--] TEXT|-\n"
          "       vkbd [-d MS] [-g MS] -k CHORD...\n");
  return 2;
}

// Refuse unless niri-harness started us for its own nested display. Run by
// hand, an injector would type into whatever WAYLAND_DISPLAY the shell
// inherited, which is often the user's real desktop.
static void require_harness_target(const char *prog) {
  const char *want = getenv("NIRI_HARNESS_INJECT_DISPLAY");
  const char *have = getenv("WAYLAND_DISPLAY");
  if (!want || !*want || !have || strcmp(want, have) != 0) {
    fprintf(stderr,
            "%s: refusing to inject input outside niri-harness; run it through "
            "`niri-harness --session NAME key|type|click`\n",
            prog);
    exit(2);
  }
  // libwayland prefers an inherited socket to WAYLAND_DISPLAY, and that
  // socket could lead anywhere. Only the display just checked will do.
  unsetenv("WAYLAND_SOCKET");
}

int main(int argc, char **argv) {
  require_harness_target("vkbd");
  unsigned delay_ms = DEFAULT_KEY_DELAY_MS;
  unsigned gap_ms = 0;
  int chords = 0;
  int argi = 1;
  while (argi < argc && argv[argi][0] == '-') {
    if (!strcmp(argv[argi], "--")) {
      argi++;
      break;
    } else if (!strcmp(argv[argi], "-d") || !strcmp(argv[argi], "-g")) {
      if (argi + 1 >= argc) {
        fprintf(stderr, "vkbd: %s needs a millisecond value\n", argv[argi]);
        return 2;
      }
      char *end = NULL;
      errno = 0;
      unsigned long ms = strtoul(argv[argi + 1], &end, 10);
      if (errno || end == argv[argi + 1] || *end || argv[argi + 1][0] == '-' || ms > 60000) {
        fprintf(stderr, "vkbd: %s takes milliseconds from 0 to 60000, not %s\n", argv[argi],
                argv[argi + 1]);
        return 2;
      }
      *(argv[argi][1] == 'd' ? &delay_ms : &gap_ms) = (unsigned)ms;
      argi += 2;
    } else if (!strcmp(argv[argi], "-q")) {
      quiet = 1;
      argi++;
    } else if (!strcmp(argv[argi], "-k")) {
      chords = 1;
      argi++;
      break;
    } else {
      return usage();
    }
  }
  if (argi >= argc || (!chords && argi + 1 != argc)) {
    return usage();
  }

  struct unit *units = NULL;
  size_t unit_count = 0;
  if (chords) {
    unit_count = (size_t)(argc - argi);
    units = calloc(unit_count, sizeof(*units));
    if (!units) {
      return 1;
    }
    for (size_t i = 0; i < unit_count; i++) {
      if (parse_chord(argv[argi + (int)i], &units[i]) < 0) {
        return 2;
      }
    }
  } else {
    char *text = strcmp(argv[argi], "-") ? argv[argi] : read_stdin_text();
    if (!text || parse_text(text, &units, &unit_count) < 0) {
      return 1;
    }
  }

  struct injector in = {.delay_ms = delay_ms};
  in.context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (!in.context) {
    fprintf(stderr, "vkbd: no xkb context\n");
    return 1;
  }
  // The compositor is told exactly this keymap, so the layout the keycodes are
  // resolved against and the layout they are interpreted in are the same one.
  // Anything else types mojibake on a non-US host.
  struct xkb_rule_names names = {
      .rules = NULL, .model = NULL, .layout = "us", .variant = NULL, .options = NULL};
  in.base = xkb_keymap_new_from_names(in.context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (!in.base) {
    fprintf(stderr, "vkbd: cannot compile a keymap\n");
    return 1;
  }
  in.base_text = xkb_keymap_get_as_string(in.base, XKB_KEYMAP_FORMAT_TEXT_V1);
  if (!in.base_text) {
    fprintf(stderr, "vkbd: cannot serialise the keymap\n");
    return 1;
  }
  const xkb_mod_index_t shift_index = xkb_keymap_mod_get_index(in.base, XKB_MOD_NAME_SHIFT);
  in.shift_mask = shift_index == XKB_MOD_INVALID ? 0 : (1u << shift_index);
  struct key_site shift = locate(in.base, 0, XKB_KEY_Shift_L);
  struct key_site numlock = locate(in.base, 0, XKB_KEY_Num_Lock);
  if (!shift.found || !numlock.found) {
    fprintf(stderr, "vkbd: the keymap has no %s key\n", shift.found ? "NumLock" : "shift");
    return 1;
  }
  in.shift_key = shift.keycode;
  in.numlock_key = numlock.keycode;
  // Which modifier NumLock locks is the keymap's business; ask it.
  struct xkb_state *probe = xkb_state_new(in.base);
  xkb_state_update_key(probe, in.numlock_key, XKB_KEY_DOWN);
  xkb_state_update_key(probe, in.numlock_key, XKB_KEY_UP);
  in.numlock_mask = xkb_state_serialize_mods(probe, XKB_STATE_MODS_LOCKED);
  xkb_state_unref(probe);
  // Keys the layout leaves empty go first. After them come keys that only
  // carry media and launcher keysyms or F13 and above, which nothing typed
  // here uses; borrowing them too means non-US text rarely needs more than
  // one keymap. A key the command itself presses is never borrowed.
  for (int borrowing = 0; borrowing < 2; borrowing++) {
    for (xkb_keycode_t code = xkb_keymap_min_keycode(in.base);
         code <= MAX_X11_KEYCODE && code <= xkb_keymap_max_keycode(in.base); code++) {
      if (!xkb_keymap_key_get_name(in.base, code)) {
        continue;
      }
      int empty = xkb_keymap_num_layouts_for_key(in.base, code) == 0;
      if (borrowing ? !empty && borrowable(in.base, code, units, unit_count) : empty) {
        in.spare[in.spare_count++] = code;
      }
    }
  }
  for (size_t i = 0; i < unit_count; i++) {
    size_t missing = 0;
    for (size_t k = 0; k < units[i].count; k++) {
      missing += !in_base(&in, units[i].syms[k]);
    }
    if (missing > in.spare_count) {
      fprintf(stderr, "vkbd: %s%s needs more keys than the keymap can lend\n",
              units[i].source ? "chord " : "the text", units[i].source ? units[i].source : "");
      return 1;
    }
    // One key cannot be pressed as two of its levels at once: 1+exclam would
    // press 1 and drop the exclam.
    for (size_t k = 0; units[i].is_chord && k < units[i].count; k++) {
      struct key_site site = find(&in, in.base, units[i].syms[k]);
      for (size_t j = 0; site.found && j < k; j++) {
        struct key_site other = find(&in, in.base, units[i].syms[j]);
        if (other.found && other.keycode == site.keycode && units[i].syms[j] != units[i].syms[k]) {
          fprintf(stderr, "vkbd: chord %s presses one key twice\n", units[i].source);
          return 2;
        }
      }
    }
  }

  in.display = wl_display_connect(NULL);
  if (!in.display) {
    fprintf(stderr, "vkbd: cannot connect to WAYLAND_DISPLAY=%s\n",
            getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "(unset)");
    return 1;
  }
  struct wl_registry *registry = wl_display_get_registry(in.display);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  if (sync_display(&in) < 0) {
    return 1;
  }
  if (!seat || !manager) {
    fprintf(stderr, "vkbd: compositor offers no %s\n",
            manager ? "wl_seat" : "zwp_virtual_keyboard_manager_v1");
    return 1;
  }
  in.keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(manager, seat);

  // Usually one keymap covers everything. Text with more distinct non-US
  // characters than there are spare keys is typed in runs, each with its own
  // keymap, switched only between characters and with nothing held.
  xkb_keysym_t extras[MAX_X11_KEYCODE];
  size_t extra_count = 0;
  for (size_t index = 0; index < unit_count || !in.keymap;) {
    size_t end = plan_run(&in, units, index, unit_count, extras, &extra_count);
    set_shift(&in, 0);
    if (use_keymap(&in, extras, extra_count) < 0) {
      return 1;
    }
    for (; index < end; index++) {
      // Every chord was parsed before the first was pressed, so a misspelt one
      // fails the whole command rather than leaving the others half-applied.
      if (index && units[index].is_chord) {
        pause_ms(gap_ms);
      }
      if (press_unit(&in, &units[index]) < 0) {
        return 1;
      }
    }
    if (unit_count == 0) {
      break;
    }
  }
  set_shift(&in, 0);
  // Every key must reach the compositor before this process exits, or the
  // client is left with a partial string and no error - the exact failure this
  // tool replaced.
  // A lock set by this run - Caps Lock, NumLock - ends with it, rather than
  // lingering in the client until the next run happens to clear it.
  zwp_virtual_keyboard_v1_modifiers(in.keyboard, 0, 0, 0, 0);
  if (sync_display(&in) < 0) {
    return 1;
  }
  zwp_virtual_keyboard_v1_destroy(in.keyboard);
  if (sync_display(&in) < 0) {
    return 1;
  }
  wl_display_disconnect(in.display);

  xkb_state_unref(in.state);
  xkb_keymap_unref(in.keymap);
  free(in.base_text);
  xkb_keymap_unref(in.base);
  xkb_context_unref(in.context);
  free(units);
  return 0;
}
