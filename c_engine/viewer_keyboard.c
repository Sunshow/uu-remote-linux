/* Replay a local compositor shortcut through zwp_virtual_keyboard_v1. The viewer runs on native
   Wayland and keeps a shortcuts inhibitor active while routing keys; to let a configured local
   shortcut execute on the local desktop, it temporarily drops the inhibitor and injects the
   chord as a fresh virtual keyboard. libwayland-client is resolved at runtime so builds without
   Wayland headers and X11-only sessions keep working. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

struct wl_interface;
struct wl_message {
    const char *name;
    const char *signature;
    const struct wl_interface **types;
};
struct wl_interface {
    const char *name;
    int version;
    int method_count;
    const struct wl_message *methods;
    int event_count;
    const struct wl_message *events;
};
struct wl_display;
struct wl_registry;
struct wl_proxy;
struct wl_registry_listener {
    void (*global)(void *data, struct wl_registry *registry, uint32_t name,
                   const char *interface, uint32_t version);
    void (*global_remove)(void *data, struct wl_registry *registry, uint32_t name);
};
struct vk_api {
    void *lib;
    struct wl_display *(*connect_display)(const char *);
    void (*disconnect_display)(struct wl_display *);
    int (*roundtrip)(struct wl_display *);
    int (*flush)(struct wl_display *);
    void *(*marshal_flags)(struct wl_proxy *, uint32_t, const struct wl_interface *,
                           uint32_t, uint32_t, ...);
    void (*destroy_proxy)(struct wl_proxy *);
    int (*add_listener)(struct wl_proxy *, void (**)(void), void *);
};
static struct vk_api api;
static int api_ready;
static pthread_mutex_t api_lock = PTHREAD_MUTEX_INITIALIZER;
static const struct wl_interface *registry_iface, *seat_iface, *kbd_iface;
static struct wl_interface vk_iface;
static struct wl_interface manager_iface;
static const struct wl_interface *manager_types[2];

static int load_api(void) {
    pthread_mutex_lock(&api_lock);
    if (api_ready) {
        int ok = api.lib != NULL;
        pthread_mutex_unlock(&api_lock);
        return ok;
    }
    api.lib = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!api.lib) {
        api_ready = 1;
        pthread_mutex_unlock(&api_lock);
        return 0;
    }
#define LOAD(field, symbol) do { *(void **)(&api.field) = dlsym(api.lib, symbol); if (!api.field) goto fail; } while (0)
    LOAD(connect_display, "wl_display_connect");
    LOAD(disconnect_display, "wl_display_disconnect");
    LOAD(roundtrip, "wl_display_roundtrip");
    LOAD(flush, "wl_display_flush");
    LOAD(marshal_flags, "wl_proxy_marshal_flags");
    LOAD(destroy_proxy, "wl_proxy_destroy");
    LOAD(add_listener, "wl_proxy_add_listener");
#undef LOAD
    registry_iface = dlsym(api.lib, "wl_registry_interface");
    seat_iface = dlsym(api.lib, "wl_seat_interface");
    kbd_iface = dlsym(api.lib, "wl_keyboard_interface");
    if (!registry_iface || !seat_iface) goto fail;
    static const struct wl_interface *vk_keymap_types[] = {NULL, NULL, NULL, NULL};
    static const struct wl_interface *vk_key_types[] = {NULL, NULL, NULL, NULL};
    static const struct wl_interface *vk_mod_types[] = {NULL, NULL, NULL, NULL};
    static const struct wl_interface *vk_destroy_types[] = {NULL, NULL, NULL, NULL};
    static const struct wl_message vk_requests[] = {
        {"keymap", "uhu", vk_keymap_types},
        {"key", "uuu", vk_key_types},
        {"modifiers", "uuuu", vk_mod_types},
        {"destroy", "", vk_destroy_types},
    };
    static const struct wl_message manager_requests[] = {
        {"create_virtual_keyboard", "on", manager_types},
    };
    vk_iface = (struct wl_interface){"zwp_virtual_keyboard_v1", 1, 4, vk_requests, 0, NULL};
    manager_iface = (struct wl_interface){"zwp_virtual_keyboard_manager_v1", 1, 1,
                                          manager_requests, 0, NULL};
    manager_types[0] = seat_iface;
    manager_types[1] = &vk_iface;
    api_ready = 1;
    pthread_mutex_unlock(&api_lock);
    return 1;
fail:
    dlclose(api.lib);
    api.lib = NULL;
    api_ready = 1;
    pthread_mutex_unlock(&api_lock);
    return 0;
}

struct globals {
    uint32_t seat, manager;
};
static void on_global(void *data, struct wl_registry *registry, uint32_t name,
                      const char *interface, uint32_t version) {
    (void)registry; (void)version;
    if (!data || !interface) return;
    struct globals *g = data;
    if (!strcmp(interface, "wl_seat") && !g->seat) g->seat = name;
    else if (!strcmp(interface, "zwp_virtual_keyboard_manager_v1") && !g->manager) g->manager = name;
}
static void on_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data; (void)registry; (void)name;
}
static uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

struct xkb_context;
struct xkb_keymap;
struct xkb_sym_api {
    void *lib;
    uint32_t (*from_name)(const char *, int);
    uint32_t (*to_lower)(uint32_t);
    uint32_t (*to_upper)(uint32_t);
    uint32_t (*to_utf32)(uint32_t);
    uint32_t (*utf32_to_keysym)(uint32_t);
    struct xkb_context *(*context_new)(int);
    void (*context_unref)(struct xkb_context *);
    struct xkb_keymap *(*keymap_new_from_string)(struct xkb_context *, const char *, int, int);
    void (*keymap_unref)(struct xkb_keymap *);
    uint32_t (*keymap_mod_get_index)(struct xkb_keymap *, const char *);
};
static struct xkb_sym_api xkb_api;
static int xkb_api_ready;

static int load_xkb_api(void) {
    pthread_mutex_lock(&api_lock);
    if (xkb_api_ready) {
        int ok = xkb_api.lib != NULL;
        pthread_mutex_unlock(&api_lock);
        return ok;
    }
    xkb_api.lib = dlopen("libxkbcommon.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!xkb_api.lib) {
        xkb_api_ready = 1;
        pthread_mutex_unlock(&api_lock);
        return 0;
    }
#define LOAD_XKB(field, symbol) do { *(void **)(&xkb_api.field) = dlsym(xkb_api.lib, symbol); if (!xkb_api.field) goto fail; } while (0)
    LOAD_XKB(from_name, "xkb_keysym_from_name");
    LOAD_XKB(to_lower, "xkb_keysym_to_lower");
    LOAD_XKB(to_upper, "xkb_keysym_to_upper");
    LOAD_XKB(to_utf32, "xkb_keysym_to_utf32");
    LOAD_XKB(utf32_to_keysym, "xkb_utf32_to_keysym");
#undef LOAD_XKB
    *(void **)(&xkb_api.context_new) = dlsym(xkb_api.lib, "xkb_context_new");
    *(void **)(&xkb_api.context_unref) = dlsym(xkb_api.lib, "xkb_context_unref");
    *(void **)(&xkb_api.keymap_new_from_string) = dlsym(xkb_api.lib, "xkb_keymap_new_from_string");
    *(void **)(&xkb_api.keymap_unref) = dlsym(xkb_api.lib, "xkb_keymap_unref");
    *(void **)(&xkb_api.keymap_mod_get_index) = dlsym(xkb_api.lib, "xkb_keymap_mod_get_index");
    xkb_api_ready = 1;
    pthread_mutex_unlock(&api_lock);
    return 1;
fail:
    dlclose(xkb_api.lib);
    memset(&xkb_api, 0, sizeof(xkb_api));
    xkb_api_ready = 1;
    pthread_mutex_unlock(&api_lock);
    return 0;
}

int uu_viewer_xkb_symbol_from_name(const char *name, uint32_t *out_utf32) {
    if (!name || !out_utf32 || !load_xkb_api()) return 0;
    uint32_t ks = xkb_api.from_name(name, 1 /* XKB_KEYSYM_CASE_INSENSITIVE */);
    if (!ks || (ks >= 0xfe00u && ks <= 0xffffu)) return 0;
    uint32_t lo = xkb_api.to_lower(ks);
    uint32_t u32 = xkb_api.to_utf32(lo);
    if (u32 < 0x20u) return 0;
    *out_utf32 = u32;
    return 1;
}

void uu_viewer_xkb_keysyms_for_utf32(uint32_t utf32, uint32_t *out_lo, uint32_t *out_hi) {
    if (!out_lo || !out_hi) return;
    if (load_xkb_api()) {
        uint32_t ks = xkb_api.utf32_to_keysym(utf32);
        if (ks) {
            *out_lo = xkb_api.to_lower(ks);
            *out_hi = xkb_api.to_upper(ks);
            return;
        }
    }
    if (utf32 >= 0x20u && utf32 <= 0xffu) {
        uint32_t lo = (utf32 >= 'A' && utf32 <= 'Z') ? (utf32 + 32u) : utf32;
        uint32_t hi = (lo >= 'a' && lo <= 'z') ? (lo - 32u) : lo;
        *out_lo = lo;
        *out_hi = hi;
    } else if (utf32 > 0xffu && utf32 <= 0x10ffffu) {
        *out_lo = 0x01000000u | utf32;
        *out_hi = *out_lo;
    } else {
        *out_lo = 0;
        *out_hi = 0;
    }
}

static uint32_t modifier_mask_for_evdev(uint32_t key) {
    if (key == 29u || key == 97u) return 4u;
    if (key == 56u || key == 100u) return 8u;
    if (key == 42u || key == 54u) return 1u;
    if (key == 125u || key == 126u) return 64u;
    return 0u;
}

static unsigned collect_mod_keys(uint32_t mods, uint32_t key, uint32_t avoid_left, unsigned mod_keys[4]) {
    unsigned mod_count = 0;
    if (mods & 4u) mod_keys[mod_count++] = (key == 29u || ((avoid_left & 4u) && key != 97u)) ? 97u : 29u;
    if (mods & 8u) mod_keys[mod_count++] = (key == 56u || ((avoid_left & 8u) && key != 100u)) ? 100u : 56u;
    if (mods & 1u) mod_keys[mod_count++] = (key == 42u || ((avoid_left & 1u) && key != 54u)) ? 54u : 42u;
    if (mods & 64u) mod_keys[mod_count++] = (key == 125u || ((avoid_left & 64u) && key != 126u)) ? 126u : 125u;
    return mod_count;
}

static int open_virtual_keyboard(uint32_t key, uint32_t key_mod, uint32_t keysym_lo, uint32_t keysym_hi,
                                 struct wl_display **out_display, struct wl_proxy **out_vk) {
    if (!load_api()) return 0;
    struct wl_display *display = api.connect_display(NULL);
    if (!display) return 0;
    struct wl_registry *registry = NULL;
    struct wl_proxy *seat = NULL, *manager = NULL, *vk = NULL;
    registry = api.marshal_flags((struct wl_proxy *)display, 1, registry_iface, 1, 0, NULL);
    if (!registry) goto fail;
    static const struct wl_registry_listener listener = {on_global, on_remove};
    struct globals g = {0, 0};
    if (api.add_listener((struct wl_proxy *)registry, (void (**)(void))&listener, &g) < 0) goto fail;
    if (api.roundtrip(display) < 0 || !g.seat || !g.manager) goto fail;
    seat = api.marshal_flags((struct wl_proxy *)registry, 0, seat_iface, 1, 0,
                             g.seat, "wl_seat", 1, NULL);
    manager = api.marshal_flags((struct wl_proxy *)registry, 0, &manager_iface, 1, 0,
                                g.manager, "zwp_virtual_keyboard_manager_v1", 1, NULL);
    /* Destroy the registry before returning so later round trips never dispatch into `g`. */
    api.destroy_proxy((struct wl_proxy *)registry);
    registry = NULL;
    if (!seat || !manager) goto fail;
    vk = api.marshal_flags(manager, 0, &vk_iface, 1, 0, seat, NULL);
    api.destroy_proxy(manager);
    manager = NULL;
    api.destroy_proxy(seat);
    seat = NULL;
    if (!vk) goto fail;
    char keymap[384];
    int n;
    if (keysym_lo && key && !key_mod && key < 248u) {
        if (keysym_hi && keysym_hi != keysym_lo) {
            n = snprintf(keymap, sizeof(keymap),
                "xkb_keymap { xkb_keycodes { include \"evdev+aliases(qwerty)\" <REPK> = %u; }; "
                "xkb_types { include \"complete\" }; xkb_compat { include \"complete\" }; "
                "xkb_symbols { include \"pc+us+inet(evdev)\" replace key <REPK> { [ 0x%x, 0x%x ] }; }; };\n",
                key + 8u, keysym_lo, keysym_hi);
        } else {
            n = snprintf(keymap, sizeof(keymap),
                "xkb_keymap { xkb_keycodes { include \"evdev+aliases(qwerty)\" <REPK> = %u; }; "
                "xkb_types { include \"complete\" }; xkb_compat { include \"complete\" }; "
                "xkb_symbols { include \"pc+us+inet(evdev)\" replace key <REPK> { [ 0x%x ] }; }; };\n",
                key + 8u, keysym_lo);
        }
    } else {
        n = snprintf(keymap, sizeof(keymap),
            "xkb_keymap { xkb_keycodes { include \"evdev+aliases(qwerty)\" }; "
            "xkb_types { include \"complete\" }; xkb_compat { include \"complete\" }; "
            "xkb_symbols { include \"pc+us+inet(evdev)\" }; };\n");
    }
    if (n <= 0 || (size_t)n >= sizeof(keymap)) goto fail;
    int fd = memfd_create("uuremote-replay", MFD_CLOEXEC);
    if (fd < 0) goto fail;
    size_t length = (size_t)n;
    int written = write(fd, keymap, length) == (ssize_t)length;
    if (written) { lseek(fd, 0, SEEK_SET); api.marshal_flags(vk, 0, NULL, 1, 0, 1u, fd, (uint32_t)length); }
    close(fd);
    if (!written || api.roundtrip(display) < 0) goto fail;
    *out_display = display;
    *out_vk = vk;
    return 1;
fail:
    if (vk) api.marshal_flags(vk, 3, NULL, 1, 1u /* WL_MARSHAL_FLAG_DESTROY */);
    if (manager) api.destroy_proxy(manager);
    if (seat) api.destroy_proxy(seat);
    if (registry) api.destroy_proxy((struct wl_proxy *)registry);
    api.disconnect_display(display);
    return 0;
}

static void send_chord_down(struct wl_proxy *vk, uint32_t mods, uint32_t key, uint32_t key_mod,
                            const unsigned *mod_keys, unsigned mod_count) {
    api.marshal_flags(vk, 2, NULL, 1, 0, mods, 0u, 0u, 0u);
    for (unsigned i = 0; i < mod_count; i++)
        api.marshal_flags(vk, 1, NULL, 1, 0, now_ms(), mod_keys[i], 1u);
    if (key) {
        api.marshal_flags(vk, 1, NULL, 1, 0, now_ms(), key, 1u);
        if (key_mod) api.marshal_flags(vk, 2, NULL, 1, 0, mods | key_mod, 0u, 0u, 0u);
    }
}

static void send_chord_up(struct wl_proxy *vk, uint32_t mods, uint32_t key, uint32_t key_mod,
                          const unsigned *mod_keys, unsigned mod_count) {
    if (key) {
        api.marshal_flags(vk, 1, NULL, 1, 0, now_ms(), key, 0u);
        if (key_mod && mods) api.marshal_flags(vk, 2, NULL, 1, 0, mods, 0u, 0u, 0u);
    }
    for (unsigned i = mod_count; i > 0; i--)
        api.marshal_flags(vk, 1, NULL, 1, 0, now_ms(), mod_keys[i - 1], 0u);
    api.marshal_flags(vk, 2, NULL, 1, 0, 0u, 0u, 0u, 0u);
}

/* mods is the XKB modifier mask: Shift=1, Ctrl=4, Alt=8, Super=64. key is a Linux evdev keycode.
   When keysym_lo is non-zero, override key+8 in the virtual keymap so active non-US layouts replay
   the exact logical symbol (including characters absent from US QWERTY). */
int uu_viewer_keyboard_replay(uint32_t mods, uint32_t key, uint32_t avoid_left, uint32_t keysym_lo, uint32_t keysym_hi) {
    if (!key && !mods) return 0;
    uint32_t key_mod = modifier_mask_for_evdev(key);
    struct wl_display *display = NULL;
    struct wl_proxy *vk = NULL;
    if (!open_virtual_keyboard(key, key_mod, keysym_lo, keysym_hi, &display, &vk)) return 0;
    unsigned mod_keys[4];
    unsigned mod_count = collect_mod_keys(mods, key, avoid_left, mod_keys);
    send_chord_down(vk, mods, key, key_mod, mod_keys, mod_count);
    api.flush(display);
    usleep(20000);
    send_chord_up(vk, mods, key, key_mod, mod_keys, mod_count);
    api.marshal_flags(vk, 3, NULL, 1, 1u /* WL_MARSHAL_FLAG_DESTROY */);
    api.flush(display);
    int ok = api.roundtrip(display) >= 0;
    api.disconnect_display(display);
    return ok;
}

struct held_vk {
    struct wl_display *display;
    struct wl_proxy *vk;
    uint32_t mods;
    uint32_t key;
    uint32_t key_mod;
    unsigned mod_keys[4];
    unsigned mod_count;
};
#define MAX_HELD_VK 4
static struct held_vk held_slots[MAX_HELD_VK];
static pthread_mutex_t held_lock = PTHREAD_MUTEX_INITIALIZER;

static int release_held_slot(struct held_vk *s) {
    if (!s->display) return 0;
    int ok = 0;
    if (s->vk) {
        send_chord_up(s->vk, s->mods, s->key, s->key_mod, s->mod_keys, s->mod_count);
        api.marshal_flags(s->vk, 3, NULL, 1, 1u /* WL_MARSHAL_FLAG_DESTROY */);
        api.flush(s->display);
        ok = api.roundtrip(s->display) >= 0;
    }
    api.disconnect_display(s->display);
    memset(s, 0, sizeof(*s));
    return ok;
}

int uu_viewer_keyboard_hold(uint32_t mods, uint32_t key, uint32_t avoid_left, uint32_t keysym_lo, uint32_t keysym_hi) {
    if (!key && !mods) return 0;
    struct held_vk stale = {0};
    pthread_mutex_lock(&held_lock);
    for (unsigned i = 0; i < MAX_HELD_VK; i++) {
        if (held_slots[i].display && held_slots[i].key == key) {
            stale = held_slots[i];
            memset(&held_slots[i], 0, sizeof(held_slots[i]));
            break;
        }
    }
    pthread_mutex_unlock(&held_lock);
    if (stale.display) (void)release_held_slot(&stale);

    uint32_t key_mod = modifier_mask_for_evdev(key);
    struct wl_display *display = NULL;
    struct wl_proxy *vk = NULL;
    if (!open_virtual_keyboard(key, key_mod, keysym_lo, keysym_hi, &display, &vk)) return 0;
    unsigned mod_keys[4];
    unsigned mod_count = collect_mod_keys(mods, key, avoid_left, mod_keys);
    send_chord_down(vk, mods, key, key_mod, mod_keys, mod_count);
    api.flush(display);
    if (api.roundtrip(display) < 0) {
        api.marshal_flags(vk, 3, NULL, 1, 1u /* WL_MARSHAL_FLAG_DESTROY */);
        api.disconnect_display(display);
        return 0;
    }
    struct held_vk evicted = {0};
    pthread_mutex_lock(&held_lock);
    unsigned slot = MAX_HELD_VK;
    for (unsigned i = 0; i < MAX_HELD_VK; i++) {
        if (!held_slots[i].display) { slot = i; break; }
    }
    if (slot == MAX_HELD_VK) {
        evicted = held_slots[0];
        slot = 0;
    }
    held_slots[slot].display = display;
    held_slots[slot].vk = vk;
    held_slots[slot].mods = mods;
    held_slots[slot].key = key;
    held_slots[slot].key_mod = key_mod;
    memcpy(held_slots[slot].mod_keys, mod_keys, sizeof(mod_keys));
    held_slots[slot].mod_count = mod_count;
    pthread_mutex_unlock(&held_lock);
    if (evicted.display) (void)release_held_slot(&evicted);
    return 1;
}

int uu_viewer_keyboard_release(uint32_t key) {
    if (!key) return 0;
    struct held_vk target = {0};
    pthread_mutex_lock(&held_lock);
    for (unsigned i = 0; i < MAX_HELD_VK; i++) {
        if (held_slots[i].display && held_slots[i].key == key) {
            target = held_slots[i];
            memset(&held_slots[i], 0, sizeof(held_slots[i]));
            break;
        }
    }
    pthread_mutex_unlock(&held_lock);
    return release_held_slot(&target);
}

void uu_viewer_keyboard_release_all(void) {
    struct held_vk targets[MAX_HELD_VK];
    pthread_mutex_lock(&held_lock);
    memcpy(targets, held_slots, sizeof(targets));
    memset(held_slots, 0, sizeof(held_slots));
    pthread_mutex_unlock(&held_lock);
    for (unsigned i = 0; i < MAX_HELD_VK; i++) {
        if (targets[i].display) (void)release_held_slot(&targets[i]);
    }
}

/* Read-only wl_keyboard observer attached to SDL's own wl_display. Some Wayland compositors
   (notably Hyprland when an input-method keyboard grab becomes active before key release) can
   leave stale modifier keycodes in their pressed-key array sent on wl_keyboard.enter while
   wl_keyboard.modifiers correctly reports mods_depressed = 0; SDL2 presses enter modifier keys
   and ignores non-virtual wl_keyboard.modifiers clears, leaving KMOD_LGUI/RGUI stuck. Observing
   the authoritative wl_keyboard events on SDL's display lets the viewer drop phantom enter keys
   and reconcile SDL modifier state in lockstep. */
struct wl_array {
    size_t size;
    size_t alloc;
    void *data;
};
struct wl_seat_listener {
    void (*capabilities)(void *data, struct wl_proxy *seat, uint32_t capabilities);
    void (*name)(void *data, struct wl_proxy *seat, const char *name);
};
struct wl_keyboard_listener {
    void (*keymap)(void *data, struct wl_proxy *kbd, uint32_t format, int32_t fd, uint32_t size);
    void (*enter)(void *data, struct wl_proxy *kbd, uint32_t serial, struct wl_proxy *surface, struct wl_array *keys);
    void (*leave)(void *data, struct wl_proxy *kbd, uint32_t serial, struct wl_proxy *surface);
    void (*key)(void *data, struct wl_proxy *kbd, uint32_t serial, uint32_t time, uint32_t key, uint32_t state);
    void (*modifiers)(void *data, struct wl_proxy *kbd, uint32_t serial, uint32_t mods_depressed,
                      uint32_t mods_latched, uint32_t mods_locked, uint32_t group);
    void (*repeat_info)(void *data, struct wl_proxy *kbd, int32_t rate, int32_t delay);
};
struct uu_wl_kbd_ev {
    uint8_t kind;   /* 1=enter, 2=leave, 3=mods, 4=key, 5=enter_key, 6=sync */
    uint8_t arg;    /* kind 3/6: depressed mask (CTRL=1, ALT=2, SHIFT=4, SUPER=8, MOD5=16); kind 4: 1=down, 0=up */
    uint16_t code;  /* kind 4/5: evdev keycode; kind 6: focused | (has_mods << 8) */
};
#define UU_WL_KBD_RING_CAP 512u
struct uu_wl_kbd {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_proxy *seat;
    struct wl_proxy *kbd;
    struct xkb_context *xkb_ctx;
    uint32_t seat_name;
    uint32_t seat_ver;
    uint32_t idx_ctrl, idx_alt, idx_shift, idx_super, idx_mod5;
    uint8_t focused;
    uint8_t depressed;
    uint8_t has_mods;
    struct uu_wl_kbd_ev ring[UU_WL_KBD_RING_CAP];
    size_t len;
};

static void push_wl_ev(struct uu_wl_kbd *k, uint8_t kind, uint8_t arg, uint16_t code) {
    if (k->len < UU_WL_KBD_RING_CAP) {
        k->ring[k->len++] = (struct uu_wl_kbd_ev){kind, arg, code};
    } else {
        uint16_t state = (uint16_t)k->focused | ((uint16_t)k->has_mods << 8);
        k->ring[0] = (struct uu_wl_kbd_ev){6u, k->depressed, state};
        k->len = 1u;
    }
}

static void destroy_obs_kbd(struct uu_wl_kbd *k) {
    if (!k->kbd) return;
    if (k->seat_ver >= 3u)
        api.marshal_flags(k->kbd, 0u /* WL_KEYBOARD_RELEASE */, NULL, k->seat_ver, 1u /* WL_MARSHAL_FLAG_DESTROY */);
    else
        api.destroy_proxy(k->kbd);
    k->kbd = NULL;
}

static void destroy_obs_seat(struct uu_wl_kbd *k) {
    destroy_obs_kbd(k);
    if (!k->seat) return;
    if (k->seat_ver >= 5u)
        api.marshal_flags(k->seat, 3u /* WL_SEAT_RELEASE */, NULL, k->seat_ver, 1u /* WL_MARSHAL_FLAG_DESTROY */);
    else
        api.destroy_proxy(k->seat);
    k->seat = NULL;
    k->seat_name = 0;
    k->seat_ver = 0;
}

static void obs_kbd_keymap(void *data, struct wl_proxy *kbd, uint32_t format, int32_t fd, uint32_t size) {
    (void)kbd;
    struct uu_wl_kbd *k = data;
    if (fd < 0) return;
    if (k && format == 1u && size > 0u && size <= (2u << 20) && k->xkb_ctx &&
        xkb_api.keymap_new_from_string && xkb_api.keymap_unref && xkb_api.keymap_mod_get_index) {
        char *buf = malloc((size_t)size + 1u);
        if (buf) {
            size_t got = 0;
            while (got < (size_t)size) {
                ssize_t r = pread(fd, buf + got, (size_t)size - got, (off_t)got);
                if (r < 0 && errno == ESPIPE) r = read(fd, buf + got, (size_t)size - got);
                if (r < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (r == 0) break;
                got += (size_t)r;
            }
            if (got > 0) {
                buf[got] = '\0';
                struct xkb_keymap *km = xkb_api.keymap_new_from_string(k->xkb_ctx, buf, 1, 0);
                if (km) {
                    k->idx_shift = xkb_api.keymap_mod_get_index(km, "Shift");
                    k->idx_ctrl = xkb_api.keymap_mod_get_index(km, "Control");
                    k->idx_alt = xkb_api.keymap_mod_get_index(km, "Mod1");
                    k->idx_super = xkb_api.keymap_mod_get_index(km, "Mod4");
                    k->idx_mod5 = xkb_api.keymap_mod_get_index(km, "Mod5");
                    xkb_api.keymap_unref(km);
                }
            }
            free(buf);
        }
    }
    close(fd);
}

static void obs_kbd_enter(void *data, struct wl_proxy *kbd, uint32_t serial,
                          struct wl_proxy *surface, struct wl_array *keys) {
    (void)kbd; (void)serial; (void)surface;
    struct uu_wl_kbd *k = data;
    if (!k) return;
    k->focused = 1u;
    push_wl_ev(k, 1u, 0u, 0u);
    if (keys && keys->data && keys->size >= sizeof(uint32_t)) {
        size_t n = keys->size / sizeof(uint32_t);
        const uint32_t *arr = (const uint32_t *)keys->data;
        for (size_t i = 0; i < n; i++) {
            if (arr[i] <= 0xffffu) push_wl_ev(k, 5u, 1u, (uint16_t)arr[i]);
        }
    }
}

static void obs_kbd_leave(void *data, struct wl_proxy *kbd, uint32_t serial, struct wl_proxy *surface) {
    (void)kbd; (void)serial; (void)surface;
    struct uu_wl_kbd *k = data;
    if (!k) return;
    k->focused = 0u;
    k->depressed = 0u;
    k->has_mods = 1u;
    push_wl_ev(k, 2u, 0u, 0u);
}

static void obs_kbd_key(void *data, struct wl_proxy *kbd, uint32_t serial,
                        uint32_t time, uint32_t key, uint32_t state) {
    (void)kbd; (void)serial; (void)time;
    struct uu_wl_kbd *k = data;
    if (!k) return;
    push_wl_ev(k, 4u, state ? 1u : 0u, key <= 0xffffu ? (uint16_t)key : 0xffffu);
}

static void obs_kbd_modifiers(void *data, struct wl_proxy *kbd, uint32_t serial, uint32_t mods_depressed,
                              uint32_t mods_latched, uint32_t mods_locked, uint32_t group) {
    (void)kbd; (void)serial; (void)mods_latched; (void)mods_locked; (void)group;
    struct uu_wl_kbd *k = data;
    if (!k) return;
    uint8_t mask = 0u;
    if (k->idx_ctrl < 32u && (mods_depressed & (1u << k->idx_ctrl))) mask |= 1u;
    if (k->idx_alt < 32u && (mods_depressed & (1u << k->idx_alt))) mask |= 2u;
    if (k->idx_shift < 32u && (mods_depressed & (1u << k->idx_shift))) mask |= 4u;
    if (k->idx_super < 32u && (mods_depressed & (1u << k->idx_super))) mask |= 8u;
    if (k->idx_mod5 < 32u && (mods_depressed & (1u << k->idx_mod5))) mask |= 16u;
    k->depressed = mask;
    k->has_mods = 1u;
    push_wl_ev(k, 3u, mask, 0u);
}

static void obs_kbd_repeat_info(void *data, struct wl_proxy *kbd, int32_t rate, int32_t delay) {
    (void)data; (void)kbd; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener obs_kbd_listener = {
    obs_kbd_keymap, obs_kbd_enter, obs_kbd_leave, obs_kbd_key, obs_kbd_modifiers, obs_kbd_repeat_info,
};

static void obs_seat_caps(void *data, struct wl_proxy *seat, uint32_t caps) {
    (void)seat;
    struct uu_wl_kbd *k = data;
    if (!k || !k->seat) return;
    if (caps & 2u /* WL_SEAT_CAPABILITY_KEYBOARD */) {
        if (!k->kbd) {
            k->kbd = api.marshal_flags(k->seat, 1u /* WL_SEAT_GET_KEYBOARD */, kbd_iface, k->seat_ver, 0, NULL);
            if (k->kbd) (void)api.add_listener(k->kbd, (void (**)(void))&obs_kbd_listener, k);
        }
    } else if (k->kbd) {
        destroy_obs_kbd(k);
        k->focused = 0u;
        k->depressed = 0u;
    }
}

static void obs_seat_name(void *data, struct wl_proxy *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener obs_seat_listener = {obs_seat_caps, obs_seat_name};

static void obs_reg_global(void *data, struct wl_registry *registry, uint32_t name,
                           const char *interface, uint32_t version) {
    struct uu_wl_kbd *k = data;
    if (!k || !interface || k->seat || strcmp(interface, "wl_seat") != 0) return;
    uint32_t ver = version < 5u ? version : 5u;
    if (!ver) ver = 1u;
    k->seat = api.marshal_flags((struct wl_proxy *)registry, 0u, seat_iface, ver, 0,
                                name, "wl_seat", ver, NULL);
    if (!k->seat) return;
    k->seat_name = name;
    k->seat_ver = ver;
    (void)api.add_listener(k->seat, (void (**)(void))&obs_seat_listener, k);
}

static void obs_reg_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)registry;
    struct uu_wl_kbd *k = data;
    if (!k || !k->seat || k->seat_name != name) return;
    destroy_obs_seat(k);
    k->focused = 0u;
    k->depressed = 0u;
}

static const struct wl_registry_listener obs_reg_listener = {obs_reg_global, obs_reg_remove};

void uu_viewer_wayland_kbd_destroy(struct uu_wl_kbd *k) {
    if (!k) return;
    destroy_obs_seat(k);
    if (k->registry) {
        api.destroy_proxy((struct wl_proxy *)k->registry);
        k->registry = NULL;
    }
    if (k->display) (void)api.flush(k->display);
    if (k->xkb_ctx && xkb_api.context_unref) {
        xkb_api.context_unref(k->xkb_ctx);
        k->xkb_ctx = NULL;
    }
    free(k);
}

struct uu_wl_kbd *uu_viewer_wayland_kbd_create(void *wl_display) {
    if (!wl_display || !load_api() || !kbd_iface) return NULL;
    struct uu_wl_kbd *k = calloc(1u, sizeof(*k));
    if (!k) return NULL;
    k->display = wl_display;
    k->idx_shift = 0u;
    k->idx_ctrl = 2u;
    k->idx_alt = 3u;
    k->idx_super = 6u;
    k->idx_mod5 = 7u;
    if (load_xkb_api() && xkb_api.context_new)
        k->xkb_ctx = xkb_api.context_new(0);
    k->registry = api.marshal_flags((struct wl_proxy *)k->display, 1u, registry_iface, 1u, 0, NULL);
    if (!k->registry ||
        api.add_listener((struct wl_proxy *)k->registry, (void (**)(void))&obs_reg_listener, k) < 0 ||
        api.roundtrip(k->display) < 0 || !k->seat ||
        api.roundtrip(k->display) < 0) {
        uu_viewer_wayland_kbd_destroy(k);
        return NULL;
    }
    return k;
}

size_t uu_viewer_wayland_kbd_drain(struct uu_wl_kbd *k, struct uu_wl_kbd_ev *out, size_t cap,
                                   uint8_t *out_focused, uint8_t *out_depressed, uint8_t *out_has_mods) {
    if (!k) return 0;
    if (out_focused) *out_focused = k->focused;
    if (out_depressed) *out_depressed = k->depressed;
    if (out_has_mods) *out_has_mods = k->has_mods;
    size_t n = k->len;
    k->len = 0;
    if (!out || cap == 0 || n == 0) return 0;
    if (n <= cap) {
        memcpy(out, k->ring, n * sizeof(k->ring[0]));
        return n;
    }
    out[0] = (struct uu_wl_kbd_ev){6u, k->depressed, (uint16_t)k->focused | ((uint16_t)k->has_mods << 8)};
    return 1u;
}
