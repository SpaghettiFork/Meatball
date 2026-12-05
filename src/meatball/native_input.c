/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "pointer-constraints.h"
#include "relative-pointer.h"
#include "server.h"

#include <X11/extensions/XI.h>
#include <X11/extensions/XI2.h>
#include <X11/extensions/XI2proto.h>
#include <X11/extensions/shapeconst.h>
#include <exevents.h>
#include <extnsionst.h>
#include <inputstr.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <regionstr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-protocol.h>
#include <window.h>
#include <xkbsrv.h>

#define SEAT_VERSION 5
#define CONSTRAINTS_VERSION 1
#define RELATIVE_POINTER_VERSION 1
#define SEAT_NAME_FORMAT "spaghetti-seat-%d-%d"
#define SEAT_NAME_SIZE 64
#define INPUT_QUEUE_LIMIT (1024 * 1024)
#define INPUT_DISPATCH_LIMIT 256
#define XORG_KEYCODE_OFFSET 8
#define KEYCODE_COUNT 256
#define X11_SCROLL_UP 4
#define X11_SCROLL_DOWN 5
#define X11_SCROLL_LEFT 6
#define X11_SCROLL_RIGHT 7
#define X11_SIDE_BUTTON 8
#define X11_LEFT_BUTTON 1
#define X11_MIDDLE_BUTTON 2
#define X11_RIGHT_BUTTON 3
#define SCROLL_STEP 10
#define SCROLL_AXIS_COUNT 2
#define FIXED_32_ONE 4294967296.0
#define FIXED_16_ONE 65536.0
#define MILLISECONDS_PER_SECOND 1000
#define MICROSECONDS_PER_MILLISECOND 1000
#define INVALID_KEYMAP_FD (-1)
#define INPUT_SERIAL_LIMIT 128

enum ResourceKind
{
    RESOURCE_SEAT,
    RESOURCE_POINTER,
    RESOURCE_KEYBOARD,
    RESOURCE_RELATIVE_POINTER,
};

enum InputKind
{
    INPUT_XI,
    INPUT_STATE,
    INPUT_KEYMAP,
    INPUT_CONTROLS,
    INPUT_RELATIVE_MOTION,
};

struct RelativeMotion
{
    uint64_t time;
    wl_fixed_t dx, dy, dx_unaccel, dy_unaccel;
    int grab_client;
};

struct ScrollSample
{
    uint32_t time;
    int source;
    int axis[SCROLL_AXIS_COUNT];
    double position[SCROLL_AXIS_COUNT], increment[SCROLL_AXIS_COUNT];
    unsigned int delivered;
};

struct Modifiers
{
    uint32_t depressed, latched, locked, group;
};

struct InputSerial
{
    uint32_t serial;
    uint64_t client;
    XID action_window;
};

struct PointerConstraint
{
    struct wl_list seat_link, surface_link;
    struct wl_resource *resource;
    struct MbSeat *seat;
    MbSurface *surface;
    pixman_region32_t region, pending;
    uint64_t revision, pending_revision;
    Bool region_default, pending_default, locked, oneshot;
    int32_t x, y;
    Window window;
    unsigned int refs;
};

struct ConstraintCommit
{
    struct wl_list link;
    struct PointerConstraint *constraint;
    pixman_region32_t region;
    uint64_t revision;
    Bool region_default;
};

struct MbSeat
{
    struct wl_list link, resources, constraints;
    struct PointerConstraint *constraint;
    struct wl_global *global;
    uint64_t lifetime;
    int pointer_id, keyboard_id;
    Bool seen, removed, retire_pending;
    uint32_t capabilities, had_capabilities;
    char name[SEAT_NAME_SIZE];
    int keymap_fd;
    uint32_t keymap_size;
    XID keyboard_subscription;
    int32_t repeat_rate, repeat_delay;
    MbSurface *pointer_focus, *keyboard_focus, *grab_focus, *pointer_root;
    MbSurface *popup_grab;
    uint32_t popup_serial;
    uint32_t enter_serial, button_serial;
    unsigned int serial_index;
    struct InputSerial serials[INPUT_SERIAL_LIMIT];
    uint64_t drag_owner;
    uint32_t drag_enter_serial;
    ScreenPtr drag_screen;
    unsigned char keys[DOWN_LENGTH], buttons[DOWN_LENGTH];
    unsigned char input_method_keys[DOWN_LENGTH];
    unsigned char input_method_releases[DOWN_LENGTH];
    unsigned int button_count, grab_button;
    unsigned int relative_pointers;
    struct ScrollSample scroll;
    wl_fixed_t pointer_x, pointer_y;
    int32_t root_x, root_y;
    double root_pointer_x, root_pointer_y;
    struct Modifiers modifiers;
    MbSurface *cursor_surface;
    ScreenPtr cursor_output_screen;
    double cursor_output_x, cursor_output_y;
    uint64_t cursor_owner;
    XID cursor;
    int64_t hotspot_x, hotspot_y;
};

struct InputResource
{
    struct wl_list link;
    struct wl_resource *resource;
    struct MbSeat *seat;
    MbClient *client;
    enum ResourceKind kind;
};

struct InputEvent
{
    struct wl_list link;
    enum InputKind kind;
    uint64_t client, seat;
    uint64_t target_client;
    XID target_window, native_window;
    int target_screen;
    Bool redirected_pointer;
    wl_fixed_t scroll_delta[SCROLL_AXIS_COUNT];
    size_t size, charge;
    unsigned char keys[DOWN_LENGTH];
    struct Modifiers modifiers;
    int keymap_fd;
    uint32_t keymap_size;
    int32_t repeat_rate, repeat_delay;
    unsigned char data[];
};

struct MbInput
{
    struct wl_global *constraints_global, *relative_pointer_global;
    struct wl_list seats, events;
    size_t queued;
    int xi_opcode;
    Atom touchpad_type;
    Bool callback_registered, relative_motion_registered;
};

static uint64_t next_seat_lifetime;

static wl_fixed_t input_fixed (double value);

static MbSurface *root_for_window (WindowPtr);
static void pointer_focus (struct MbSeat *, MbSurface *, wl_fixed_t,
                           wl_fixed_t);
static void keyboard_focus (struct MbSeat *, MbSurface *,
                            const unsigned char *);
static void bind_seat (struct wl_client *, void *, uint32_t, uint32_t);
static void pointer_motion (struct MbSeat *, MbSurface *, double, double,
                            uint32_t, Bool);

static struct MbSeat *
find_seat (int device_id)
{
    struct MbSeat *seat;

    wl_list_for_each (seat, &compositor.input->seats, link)
    {
        if (!seat->removed && !seat->retire_pending &&
            (seat->pointer_id == device_id || seat->keyboard_id == device_id))
            return seat;
    }
    return NULL;
}

static struct MbSeat *
find_seat_id (uint64_t id)
{
    struct MbSeat *seat;

    if (!compositor.input)
        return NULL;
    wl_list_for_each (seat, &compositor.input->seats, link)
    {
        if (seat->lifetime == id)
            return seat;
    }
    return NULL;
}

static void
record_serial (struct MbSeat *seat, MbClient *client, uint32_t serial,
               XID action)
{
    unsigned int previous =
        (seat->serial_index + INPUT_SERIAL_LIMIT - 1) % INPUT_SERIAL_LIMIT;

    if (seat->serials[previous].serial == serial &&
        seat->serials[previous].client == client->lifetime)
        return;
    seat->serials[seat->serial_index] = (struct InputSerial){
        .serial = serial, .client = client->lifetime, .action_window = action
    };
    seat->serial_index = (seat->serial_index + 1) % INPUT_SERIAL_LIMIT;
}

MbSurface *
mb_input_keyboard_surface (uint64_t id)
{
    struct MbSeat *seat = find_seat_id (id);

    if (!seat || seat->removed || seat->retire_pending ||
        !seat->keyboard_focus || seat->keyboard_focus->client->failed)
        return NULL;
    return seat->keyboard_focus;
}

MbClient *
mb_input_keyboard_client (uint64_t id)
{
    MbSurface *surface = mb_input_keyboard_surface (id);

    return surface ? surface->client : NULL;
}

Bool
mb_input_text_keyboard (uint64_t id, MbTextKeyboard *state)
{
    struct MbSeat *seat = find_seat_id (id);

    if (!seat || seat->removed || seat->retire_pending ||
        !(seat->capabilities & WL_SEAT_CAPABILITY_KEYBOARD))
        return FALSE;
    *state = (MbTextKeyboard){ .fd = seat->keymap_fd,
                               .size = seat->keymap_size,
                               .depressed = seat->modifiers.depressed,
                               .latched = seat->modifiers.latched,
                               .locked = seat->modifiers.locked,
                               .group = seat->modifiers.group,
                               .rate = seat->repeat_rate,
                               .delay = seat->repeat_delay };
    return TRUE;
}

void
mb_input_text_grab_released (uint64_t id)
{
    struct MbSeat *seat = find_seat_id (id);

    /* Keep previously swallowed presses out of wl_keyboard, but stop
     * forwarding their releases to any replacement input-method grab. */
    if (seat)
        memset (seat->input_method_releases, 0,
                sizeof (seat->input_method_releases));
}

Bool
mb_input_selection_serial (uint64_t id, MbClient *client, uint32_t serial)
{
    struct MbSeat *seat = find_seat_id (id);
    unsigned int i;

    if (!seat || mb_input_keyboard_client (id) != client)
        return FALSE;
    for (i = 0; i < INPUT_SERIAL_LIMIT; i++)
        if (seat->serials[i].serial == serial &&
            seat->serials[i].client == client->lifetime)
            return TRUE;
    return FALSE;
}

static void
resource_destroyed (struct wl_resource *resource)
{
    struct InputResource *input = wl_resource_get_user_data (resource);

    if (input->kind == RESOURCE_RELATIVE_POINTER)
        input->seat->relative_pointers--;
    wl_list_remove (&input->link);
    free (input);
}

static void
release (struct wl_client *client, struct wl_resource *resource)
{
    wl_resource_destroy (resource);
}

static struct InputResource *
create_resource (struct wl_client *client, struct MbSeat *seat,
                 enum ResourceKind kind, const struct wl_interface *interface,
                 uint32_t version, uint32_t id, const void *implementation)
{
    struct InputResource *input = calloc (1, sizeof (*input));

    if (!input)
        return NULL;
    input->resource = wl_resource_create (client, interface, version, id);
    if (!input->resource)
    {
        free (input);
        return NULL;
    }
    input->kind = kind;
    input->seat = seat;
    input->client = mb_client_for_wayland (client);
    wl_list_insert (seat->resources.prev, &input->link);
    wl_resource_set_implementation (input->resource, implementation, input,
                                    resource_destroyed);
    return input;
}

static void
send_pointer_frame (struct InputResource *input)
{
    if (wl_resource_get_version (input->resource) >=
        WL_POINTER_FRAME_SINCE_VERSION)
        wl_pointer_send_frame (input->resource);
}

static void
send_keyboard_enter (struct InputResource *input, uint32_t serial)
{
    struct MbSeat *seat = input->seat;
    struct wl_array keys;
    uint32_t pressed[KEYCODE_COUNT];
    unsigned int key, count = 0;

    for (key = XORG_KEYCODE_OFFSET; key < KEYCODE_COUNT; key++)
        if (BitIsOn (seat->keys, key))
            pressed[count++] = key - XORG_KEYCODE_OFFSET;
    keys = (struct wl_array){ .size = count * sizeof (*pressed),
                              .data = pressed };
    record_serial (seat, input->client, serial, None);
    wl_keyboard_send_enter (input->resource, serial,
                            seat->keyboard_focus->resource, &keys);
    wl_keyboard_send_modifiers (input->resource, serial,
                                seat->modifiers.depressed,
                                seat->modifiers.latched,
                                seat->modifiers.locked, seat->modifiers.group);
}

static void
clear_cursor (struct MbSeat *seat)
{
    if (seat->cursor && mb_client_lookup (seat->cursor_owner))
        FreeResource (seat->cursor, RT_NONE);
    seat->cursor = None;
    seat->cursor_owner = 0;
    if (seat->cursor_surface)
        mb_outputs_invalidate ();
    seat->cursor_surface = NULL;
}

static Bool
update_cursor (struct MbSeat *seat)
{
    MbClient *client = mb_client_lookup (seat->cursor_owner);
    MbSurface *root;
    WindowPtr window;
    DeviceIntPtr pointer;
    CursorPtr cursor;

    if (!client || seat->removed)
        return TRUE;
    if (dixLookupDevice (&pointer, seat->pointer_id, client->native,
                         DixUseAccess) != Success)
        return FALSE;
    if (seat->drag_owner)
    {
        if (seat->drag_owner != client->lifetime ||
            !pointer->deviceGrab.grab ||
            CLIENT_ID (pointer->deviceGrab.grab->resource) !=
                client->native->index)
            return TRUE;
        window = pointer->deviceGrab.grab->window;
    }
    else
    {
        if (!seat->pointer_focus || seat->pointer_focus->client != client)
            return TRUE;
        root = mb_subsurface_root (seat->pointer_focus);
        if (!root)
            return TRUE;
        window = mb_window_get (&root->window, DixSetAttrAccess);
        if (!window)
            return FALSE;
    }
    cursor = mb_cursor_create (client, seat->cursor_surface, seat->hotspot_x,
                               seat->hotspot_y);
    if (!cursor)
        return FALSE;
    if (seat->drag_owner)
    {
        CursorPtr previous = pointer->deviceGrab.grab->cursor;

        pointer->deviceGrab.grab->cursor = RefCursor (cursor);
        if (previous)
            FreeCursor (previous, None);
        WindowHasNewCursor (window);
    }
    else if (ChangeWindowDeviceCursor (window, pointer, cursor) != Success)
    {
        FreeResource (cursor->id, RT_NONE);
        return FALSE;
    }
    if (seat->cursor)
        FreeResource (seat->cursor, RT_NONE);
    seat->cursor = cursor->id;
    return TRUE;
}

static void
set_cursor (struct wl_client *client, struct wl_resource *resource,
            uint32_t serial, struct wl_resource *surface_resource, int32_t x,
            int32_t y)
{
    struct InputResource *input = wl_resource_get_user_data (resource);
    struct MbSeat *seat = input->seat;
    MbSurface *surface =
        surface_resource ? wl_resource_get_user_data (surface_resource) : NULL;

    if (seat->drag_owner)
    {
        if (seat->drag_owner != input->client->lifetime ||
            serial != seat->drag_enter_serial)
            return;
    }
    else if (!seat->pointer_focus ||
             seat->pointer_focus->client != input->client ||
             serial != seat->enter_serial)
        return;
    if (surface && surface->role != MB_ROLE_NONE &&
        surface->role != MB_ROLE_CURSOR)
    {
        wl_resource_post_error (resource, WL_POINTER_ERROR_ROLE,
                                "cursor surface already has a role");
        return;
    }
    clear_cursor (seat);
    seat->cursor_owner = input->client->lifetime;
    seat->cursor_surface = surface;
    seat->hotspot_x = x;
    seat->hotspot_y = y;
    if (surface)
    {
        surface->role = MB_ROLE_CURSOR;
        mb_surface_update (surface);
    }
    else if (!update_cursor (seat))
        wl_resource_post_no_memory (resource);
}

static ScreenPtr
cursor_screen (struct MbSeat *seat)
{
    MbSurface *root;

    if (seat->drag_owner)
        return seat->drag_screen;
    root =
        seat->pointer_focus ? mb_subsurface_root (seat->pointer_focus) : NULL;
    return root ? root->window.screen : NULL;
}

Bool
mb_input_cursor_intersects (MbSurface *cursor, ScreenPtr screen,
                            const pixman_box32_t *node,
                            const pixman_box32_t *output)
{
    struct MbSeat *seat;

    if (!compositor.input)
        return FALSE;
    wl_list_for_each (seat, &compositor.input->seats, link)
    {
        double x, y;

        if (seat->removed || seat->cursor_surface != cursor ||
            cursor_screen (seat) != screen)
            continue;
        x = seat->root_pointer_x - seat->hotspot_x + screen->x;
        y = seat->root_pointer_y - seat->hotspot_y + screen->y;
        if (x + node->x1 < output->x2 && x + node->x2 > output->x1 &&
            y + node->y1 < output->y2 && y + node->y2 > output->y1)
            return TRUE;
    }
    return FALSE;
}

Bool
mb_input_cursor_visible (MbSurface *surface)
{
    struct MbSeat *seat;

    if (!compositor.input)
        return FALSE;
    wl_list_for_each (seat, &compositor.input->seats, link)
    {
        if (!seat->removed && seat->cursor_surface == surface &&
            (seat->drag_owner == surface->client->lifetime ||
             (seat->pointer_focus &&
              seat->pointer_focus->client == surface->client)))
            return TRUE;
    }
    return FALSE;
}

Bool
mb_input_cursor_changed (MbSurface *surface)
{
    struct MbSeat *seat;

    if (!compositor.input || surface->role != MB_ROLE_CURSOR)
        return TRUE;
    wl_list_for_each (seat, &compositor.input->seats, link)
    {
        if (seat->cursor_surface != surface)
            continue;
        seat->hotspot_x -= surface->offset_x;
        seat->hotspot_y -= surface->offset_y;
        if (!update_cursor (seat))
            return FALSE;
    }
    return TRUE;
}

static const struct wl_pointer_interface pointer_implementation = {
    .set_cursor = set_cursor,
    .release = release,
};

static const struct zwp_relative_pointer_v1_interface
    relative_pointer_implementation = {
        .destroy = release,
    };

static void
get_relative_pointer (struct wl_client *client, struct wl_resource *resource,
                      uint32_t id, struct wl_resource *pointer)
{
    struct InputResource *binding = wl_resource_get_user_data (pointer);
    struct MbSeat *seat = binding->seat;

    if (!create_resource (client, seat, RESOURCE_RELATIVE_POINTER,
                          &zwp_relative_pointer_v1_interface,
                          wl_resource_get_version (resource), id,
                          &relative_pointer_implementation))
    {
        wl_resource_post_no_memory (resource);
        return;
    }
    seat->relative_pointers++;
}

static const struct zwp_relative_pointer_manager_v1_interface
    relative_pointer_manager_implementation = {
        .destroy = release,
        .get_relative_pointer = get_relative_pointer,
    };

static void
bind_relative_pointer_manager (struct wl_client *client, void *data,
                               uint32_t version, uint32_t id)
{
    struct wl_resource *resource = wl_resource_create (
        client, &zwp_relative_pointer_manager_v1_interface, version, id);

    if (!resource)
    {
        wl_client_post_no_memory (client);
        return;
    }
    wl_resource_set_implementation (
        resource, &relative_pointer_manager_implementation, NULL, NULL);
}

static const struct wl_keyboard_interface keyboard_implementation = {
    .release = release,
};

static void
get_pointer (struct wl_client *client, struct wl_resource *resource,
             uint32_t id)
{
    struct InputResource *binding = wl_resource_get_user_data (resource);
    struct MbSeat *seat = binding->seat;
    DeviceIntPtr pointer;
    struct InputResource *input;

    if (!seat->removed &&
        dixLookupDevice (&pointer, seat->pointer_id, binding->client->native,
                         DixUseAccess) != Success)
    {
        wl_client_post_implementation_error (client,
                                             "pointer device access denied");
        return;
    }
    input = create_resource (
        client, seat, RESOURCE_POINTER, &wl_pointer_interface,
        wl_resource_get_version (resource), id, &pointer_implementation);

    if (!input)
    {
        wl_resource_post_no_memory (resource);
        return;
    }
    if (seat->pointer_focus && seat->pointer_focus->client == input->client)
    {
        record_serial (seat, input->client, seat->enter_serial, None);
        wl_pointer_send_enter (input->resource, seat->enter_serial,
                               seat->pointer_focus->resource, seat->pointer_x,
                               seat->pointer_y);
        send_pointer_frame (input);
    }
}

static void
get_keyboard (struct wl_client *client, struct wl_resource *resource,
              uint32_t id)
{
    struct InputResource *binding = wl_resource_get_user_data (resource);
    struct MbSeat *seat = binding->seat;
    struct InputResource *input;
    DeviceIntPtr keyboard;

    if (seat->keymap_fd == INVALID_KEYMAP_FD &&
        !(seat->removed &&
          (seat->had_capabilities & WL_SEAT_CAPABILITY_KEYBOARD)))
    {
        wl_resource_post_error (resource, WL_SEAT_ERROR_MISSING_CAPABILITY,
                                "seat has no keyboard");
        return;
    }
    if (!seat->removed &&
        dixLookupDevice (&keyboard, seat->keyboard_id, binding->client->native,
                         DixGetAttrAccess) != Success)
    {
        wl_client_post_implementation_error (client,
                                             "keyboard device access denied");
        return;
    }
    input = create_resource (
        client, seat, RESOURCE_KEYBOARD, &wl_keyboard_interface,
        wl_resource_get_version (resource), id, &keyboard_implementation);
    if (!input)
    {
        wl_resource_post_no_memory (resource);
        return;
    }
    if (seat->removed)
        return;
    wl_keyboard_send_keymap (input->resource, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                             seat->keymap_fd, seat->keymap_size);
    if (wl_resource_get_version (input->resource) >=
        WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
        wl_keyboard_send_repeat_info (input->resource, seat->repeat_rate,
                                      seat->repeat_delay);
    if (seat->keyboard_focus && seat->keyboard_focus->client == input->client)
        send_keyboard_enter (input,
                             wl_display_next_serial (compositor.wl_display));
}

static void
get_touch (struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    wl_resource_post_error (resource, WL_SEAT_ERROR_MISSING_CAPABILITY,
                            "seat has no touch capability");
}

static const struct wl_seat_interface seat_implementation = {
    .get_pointer = get_pointer,
    .get_keyboard = get_keyboard,
    .get_touch = get_touch,
    .release = release,
};

static void
constraint_unref (struct PointerConstraint *constraint)
{
    if (--constraint->refs)
        return;
    pixman_region32_fini (&constraint->region);
    pixman_region32_fini (&constraint->pending);
    free (constraint);
}

static void
constraint_detach (struct PointerConstraint *constraint)
{
    wl_list_remove (&constraint->seat_link);
    wl_list_init (&constraint->seat_link);
    wl_list_remove (&constraint->surface_link);
    wl_list_init (&constraint->surface_link);
    constraint->seat = NULL;
    constraint->surface = NULL;
}

static Bool
constraint_owns_grab (struct MbSeat *seat, GrabPtr grab)
{
    return seat->constraint && grab && grab->confineTo &&
           grab->confineTo->drawable.id == seat->constraint->window;
}

static void
constraint_deactivate (struct PointerConstraint *constraint, Bool notify)
{
    Window id = constraint->window;
    struct MbSeat *seat;
    ClientPtr client;
    DeviceIntPtr pointer;
    WindowPtr window;

    if (!id)
        return;
    seat = constraint->seat;
    client = constraint->surface->client->native;
    if (client &&
        dixLookupDevice (&pointer, seat->pointer_id, client, DixGrabAccess) ==
            Success &&
        constraint_owns_grab (seat, pointer->deviceGrab.grab))
        pointer->deviceGrab.DeactivateGrab (pointer);
    constraint->window = None;
    seat->constraint = NULL;
    if (client &&
        dixLookupWindow (&window, id, client, DixDestroyAccess) == Success)
        FreeResource (id, RT_NONE);
    if (notify && !constraint->surface->client->failed)
    {
        if (constraint->locked)
            zwp_locked_pointer_v1_send_unlocked (constraint->resource);
        else
            zwp_confined_pointer_v1_send_unconfined (constraint->resource);
    }
    if (constraint->oneshot)
        constraint_detach (constraint);
}

static void
constraint_destroyed (struct wl_resource *resource)
{
    struct PointerConstraint *constraint =
        wl_resource_get_user_data (resource);

    if (constraint->window)
        constraint_deactivate (constraint, FALSE);
    constraint_detach (constraint);
    constraint_unref (constraint);
}

static void
constraint_destroy (struct wl_client *client, struct wl_resource *resource)
{
    wl_resource_destroy (resource);
}

static void
constraint_set_region (struct wl_client *client, struct wl_resource *resource,
                       struct wl_resource *region)
{
    struct PointerConstraint *constraint =
        wl_resource_get_user_data (resource);

    if (!constraint->surface)
        return;
    if (region && !pixman_region32_copy (&constraint->pending,
                                         wl_resource_get_user_data (region)))
        wl_resource_post_no_memory (resource);
    else
    {
        constraint->pending_default = !region;
        constraint->pending_revision++;
    }
}

static void
constraint_hint (struct wl_client *client, struct wl_resource *resource,
                 wl_fixed_t x, wl_fixed_t y)
{
    /* Preserve the position at which the pointer was unlocked. */
}

static const struct zwp_locked_pointer_v1_interface lock_implementation = {
    .destroy = constraint_destroy,
    .set_cursor_position_hint = constraint_hint,
    .set_region = constraint_set_region,
};

static const struct zwp_confined_pointer_v1_interface
    confine_implementation = {
        .destroy = constraint_destroy,
        .set_region = constraint_set_region,
    };

static void
create_constraint (struct wl_client *client, struct wl_resource *manager,
                   uint32_t id, struct wl_resource *surface_resource,
                   struct wl_resource *pointer, struct wl_resource *region,
                   uint32_t lifetime, Bool locked)
{
    MbSurface *surface = wl_resource_get_user_data (surface_resource);
    struct InputResource *input = wl_resource_get_user_data (pointer);
    struct PointerConstraint *constraint;

    wl_list_for_each (constraint, &surface->constraints, surface_link)
    {
        if (constraint->seat != input->seat)
            continue;
        wl_resource_post_error (
            manager, ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
            "surface already has a constraint for this seat");
        return;
    }
    if (lifetime != ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT &&
        lifetime != ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT)
    {
        wl_client_post_implementation_error (
            client, "invalid pointer constraint lifetime");
        return;
    }
    constraint = calloc (1, sizeof (*constraint));
    if (!constraint)
        goto no_memory;
    constraint->refs = 1;
    pixman_region32_init (&constraint->region);
    pixman_region32_init (&constraint->pending);
    if (region &&
        (!pixman_region32_copy (&constraint->region,
                                wl_resource_get_user_data (region)) ||
         !pixman_region32_copy (&constraint->pending, &constraint->region)))
        goto free_constraint;
    constraint->resource =
        wl_resource_create (client,
                            locked ? &zwp_locked_pointer_v1_interface
                                   : &zwp_confined_pointer_v1_interface,
                            wl_resource_get_version (manager), id);
    if (!constraint->resource)
        goto free_constraint;
    constraint->locked = locked;
    constraint->oneshot =
        lifetime == ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT;
    constraint->region_default = constraint->pending_default = !region;
    wl_list_init (&constraint->surface_link);
    wl_list_init (&constraint->seat_link);
    if (!input->seat->removed && !input->seat->retire_pending)
    {
        constraint->surface = surface;
        constraint->seat = input->seat;
        wl_list_insert (&surface->constraints, &constraint->surface_link);
        wl_list_insert (&input->seat->constraints, &constraint->seat_link);
    }
    wl_resource_set_implementation (constraint->resource,
                                    locked ? (const void *)&lock_implementation
                                           : &confine_implementation,
                                    constraint, constraint_destroyed);
    return;

free_constraint:
    constraint_unref (constraint);
no_memory:
    wl_client_post_no_memory (client);
}

static void
lock_pointer (struct wl_client *client, struct wl_resource *manager,
              uint32_t id, struct wl_resource *surface,
              struct wl_resource *pointer, struct wl_resource *region,
              uint32_t lifetime)
{
    create_constraint (client, manager, id, surface, pointer, region, lifetime,
                       TRUE);
}

static void
confine_pointer (struct wl_client *client, struct wl_resource *manager,
                 uint32_t id, struct wl_resource *surface,
                 struct wl_resource *pointer, struct wl_resource *region,
                 uint32_t lifetime)
{
    create_constraint (client, manager, id, surface, pointer, region, lifetime,
                       FALSE);
}

static const struct zwp_pointer_constraints_v1_interface
    constraints_implementation = {
        .destroy = constraint_destroy,
        .lock_pointer = lock_pointer,
        .confine_pointer = confine_pointer,
    };

static void
bind_constraints (struct wl_client *client, void *data, uint32_t version,
                  uint32_t id)
{
    struct wl_resource *resource = wl_resource_create (
        client, &zwp_pointer_constraints_v1_interface, version, id);

    if (resource)
        wl_resource_set_implementation (resource, &constraints_implementation,
                                        NULL, NULL);
    else
        wl_client_post_no_memory (client);
}

Bool
mb_input_capture_constraints (MbSurfaceCommit *commit)
{
    struct PointerConstraint *constraint;

    wl_list_for_each (constraint, &commit->surface->constraints, surface_link)
    {
        struct ConstraintCommit *state;

        if (constraint->pending_revision == constraint->revision)
            continue;
        state = calloc (1, sizeof (*state));
        if (!state)
            return FALSE;
        state->constraint = constraint;
        constraint->refs++;
        state->revision = constraint->pending_revision;
        state->region_default = constraint->pending_default;
        pixman_region32_init (&state->region);
        wl_list_insert (&commit->constraints, &state->link);
        if (!state->region_default &&
            !pixman_region32_copy (&state->region, &constraint->pending))
            return FALSE;
    }
    return TRUE;
}

void
mb_input_apply_constraints (MbSurfaceCommit *commit)
{
    struct ConstraintCommit *state;

    wl_list_for_each (state, &commit->constraints, link)
    {
        struct PointerConstraint *constraint = state->constraint;

        if (constraint->surface != commit->surface)
            continue;
        pixman_region32_fini (&constraint->region);
        constraint->region = state->region;
        constraint->region_default = state->region_default;
        constraint->revision = state->revision;
        pixman_region32_init (&state->region);
    }
}

void
mb_input_free_constraints (MbSurfaceCommit *commit)
{
    struct ConstraintCommit *state, *next;

    wl_list_for_each_safe (state, next, &commit->constraints, link)
    {
        pixman_region32_fini (&state->region);
        constraint_unref (state->constraint);
        wl_list_remove (&state->link);
        free (state);
    }
}

uint64_t
mb_input_seat_id (struct wl_resource *resource)
{
    struct InputResource *input;

    if (!wl_resource_instance_of (resource, &wl_seat_interface,
                                  &seat_implementation))
        return 0;
    input = wl_resource_get_user_data (resource);
    return input->seat->lifetime;
}

Bool
mb_input_take_grab (MbSurface *surface, struct wl_resource *resource,
                    uint32_t serial, MbInteractiveGrab *result)
{
    struct InputResource *binding;
    struct MbSeat *seat;
    DeviceIntPtr pointer;
    GrabPtr grab;

    if (!wl_resource_instance_of (resource, &wl_seat_interface,
                                  &seat_implementation))
        return FALSE;
    binding = wl_resource_get_user_data (resource);
    seat = binding->seat;
    if (seat->removed || seat->retire_pending ||
        binding->client != surface->client || !seat->button_count ||
        serial != seat->button_serial || !seat->grab_focus ||
        mb_subsurface_root (seat->grab_focus) != surface ||
        !BitIsOn (seat->buttons, seat->grab_button) ||
        dixLookupDevice (&pointer, seat->pointer_id, surface->client->native,
                         DixGrabAccess) != Success)
        return FALSE;
    grab = pointer->deviceGrab.grab;
    if (!grab ||
        (!pointer->deviceGrab.implicitGrab &&
         !constraint_owns_grab (seat, grab)) ||
        CLIENT_ID (grab->resource) != surface->client->native->index)
        return FALSE;
    *result = (MbInteractiveGrab){ pointer, pointer->spriteInfo->sprite->hot.x,
                                   pointer->spriteInfo->sprite->hot.y,
                                   seat->grab_button };
    if (seat->constraint)
        constraint_deactivate (seat->constraint, TRUE);
    else
        pointer->deviceGrab.DeactivateGrab (pointer);
    pointer_focus (seat, NULL, 0, 0);
    seat->grab_focus = seat->pointer_root = NULL;
    seat->button_serial = seat->button_count = 0;
    memset (seat->buttons, 0, sizeof (seat->buttons));
    return TRUE;
}

static void
bind_seat (struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct MbSeat *seat = data;
    struct InputResource *input =
        create_resource (client, seat, RESOURCE_SEAT, &wl_seat_interface,
                         version, id, &seat_implementation);

    if (!input)
    {
        wl_client_post_no_memory (client);
        return;
    }
    wl_seat_send_capabilities (input->resource, seat->capabilities);
    if (version >= WL_SEAT_NAME_SINCE_VERSION)
        wl_seat_send_name (input->resource, seat->name);
}

static void
pointer_focus (struct MbSeat *seat, MbSurface *surface, wl_fixed_t x,
               wl_fixed_t y)
{
    struct InputResource *input;
    uint32_t serial;

    seat->pointer_x = x;
    seat->pointer_y = y;
    if (seat->pointer_focus == surface)
        return;
    if (seat->constraint && seat->constraint->surface != surface)
        constraint_deactivate (seat->constraint, TRUE);
    serial = wl_display_next_serial (compositor.wl_display);
    wl_list_for_each (input, &seat->resources, link)
    {
        if (input->kind != RESOURCE_POINTER || input->client->failed)
            continue;
        if (seat->pointer_focus &&
            seat->pointer_focus->client == input->client)
        {
            wl_pointer_send_leave (input->resource, serial,
                                   seat->pointer_focus->resource);
            send_pointer_frame (input);
        }
        if (surface && surface->client == input->client)
        {
            record_serial (seat, input->client, serial, None);
            wl_pointer_send_enter (input->resource, serial, surface->resource,
                                   x, y);
            send_pointer_frame (input);
        }
    }
    seat->pointer_focus = surface;
    seat->enter_serial = serial;
    if (seat->drag_owner)
    {
        if (!update_cursor (seat) && seat->cursor_surface)
            wl_resource_post_no_memory (seat->cursor_surface->resource);
    }
    else if (!surface || surface->client->lifetime != seat->cursor_owner)
        clear_cursor (seat);
    else if (!update_cursor (seat))
        wl_resource_post_no_memory (surface->resource);
}

static void
keyboard_focus (struct MbSeat *seat, MbSurface *surface,
                const unsigned char *keys)
{
    struct InputResource *input;
    MbSurface *previous = seat->keyboard_focus;
    uint32_t serial;

    if (previous == surface)
        return;
    serial = wl_display_next_serial (compositor.wl_display);
    seat->keyboard_focus = surface;
    memset (seat->keys, 0, sizeof (seat->keys));
    if (keys)
        for (size_t i = 0; i < sizeof (seat->keys); i++)
        {
            seat->input_method_keys[i] &= keys[i];
            seat->input_method_releases[i] &= keys[i];
            seat->keys[i] = keys[i] & ~seat->input_method_keys[i];
        }
    mb_data_keyboard_focus (seat->lifetime, surface ? surface->client : NULL);
    wl_list_for_each (input, &seat->resources, link)
    {
        if (input->kind != RESOURCE_KEYBOARD || input->client->failed)
            continue;
        if (previous && previous->client == input->client)
            wl_keyboard_send_leave (input->resource, serial,
                                    previous->resource);
        if (surface && surface->client == input->client)
            send_keyboard_enter (input, serial);
    }
    mb_text_input_focus (seat->lifetime, surface);
}

static MbSurface *
window_surface (uint64_t client, XID window)
{
    MbSurface *surface;

    wl_list_for_each (surface, &compositor.surfaces, link)
    {
        if (surface->client->lifetime == client &&
            surface->window.id == window)
            return surface;
    }
    return NULL;
}

static void
modifiers_changed (struct MbSeat *seat, struct Modifiers modifiers)
{
    struct InputResource *input;
    uint32_t serial;

    if (!memcmp (&seat->modifiers, &modifiers, sizeof (modifiers)))
        return;
    seat->modifiers = modifiers;
    serial = wl_display_next_serial (compositor.wl_display);
    mb_text_input_modifiers (seat->lifetime, serial, modifiers.depressed,
                             modifiers.latched, modifiers.locked,
                             modifiers.group);
    wl_list_for_each (input, &seat->resources, link)
    {
        if (input->kind == RESOURCE_KEYBOARD && seat->keyboard_focus &&
            input->client == seat->keyboard_focus->client &&
            !input->client->failed)
        {
            record_serial (seat, input->client, serial, None);
            wl_keyboard_send_modifiers (input->resource, serial,
                                        modifiers.depressed, modifiers.latched,
                                        modifiers.locked, modifiers.group);
        }
    }
}

static void
repeat_values (DeviceIntPtr keyboard, int32_t *rate, int32_t *delay)
{
    XkbControlsPtr controls = keyboard->key->xkbInfo->desc->ctrls;

    *rate = controls && controls->repeat_interval &&
                    (controls->enabled_ctrls & XkbRepeatKeysMask)
                ? MILLISECONDS_PER_SECOND / controls->repeat_interval
                : 0;
    *delay = controls ? controls->repeat_delay : 0;
}

static void
repeat_changed (struct MbSeat *seat, int32_t rate, int32_t delay)
{
    struct InputResource *input;

    if (seat->repeat_rate == rate && seat->repeat_delay == delay)
        return;
    seat->repeat_rate = rate;
    seat->repeat_delay = delay;
    mb_text_input_repeat (seat->lifetime, rate, delay);
    wl_list_for_each (input, &seat->resources, link)
    {
        if (input->kind == RESOURCE_KEYBOARD && !input->client->failed &&
            wl_resource_get_version (input->resource) >=
                WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
            wl_keyboard_send_repeat_info (input->resource, rate, delay);
    }
}

static struct InputEvent *
queue_event (MbClient *client, struct MbSeat *seat, enum InputKind kind,
             size_t size)
{
    struct MbInput *input = compositor.input;
    struct InputEvent *event;
    size_t charge = sizeof (*event) + size;

    if (size > INPUT_QUEUE_LIMIT || charge > INPUT_QUEUE_LIMIT - input->queued)
        goto fail;
    event = calloc (1, charge);
    if (!event)
        goto fail;
    event->client = client->lifetime;
    event->seat = seat ? seat->lifetime : 0;
    event->kind = kind;
    event->size = size;
    event->charge = charge;
    event->keymap_fd = INVALID_KEYMAP_FD;
    input->queued += charge;
    wl_list_insert (input->events.prev, &event->link);
    return event;

fail:
    mb_client_disconnect (client);
    return NULL;
}

static void
free_event (struct InputEvent *event)
{
    if (event->keymap_fd != INVALID_KEYMAP_FD)
        close (event->keymap_fd);
    compositor.input->queued -= event->charge;
    wl_list_remove (&event->link);
    free (event);
}

static Bool
queue_keymap (MbClient *client, struct MbSeat *seat, DeviceIntPtr keyboard)
{
    struct InputEvent *event;
    uint32_t size;
    int fd = mb_keymap_create (keyboard, &size);

    if (fd == INVALID_KEYMAP_FD)
        goto fail;
    event = queue_event (client, seat, INPUT_KEYMAP, 0);
    if (!event)
    {
        close (fd);
        return FALSE;
    }
    event->keymap_fd = fd;
    if (size > INPUT_QUEUE_LIMIT - compositor.input->queued)
    {
        free_event (event);
        goto fail;
    }
    event->keymap_size = size;
    event->modifiers =
        (struct Modifiers){ keyboard->key->xkbInfo->state.base_mods,
                            keyboard->key->xkbInfo->state.latched_mods,
                            keyboard->key->xkbInfo->state.locked_mods,
                            keyboard->key->xkbInfo->state.group };
    event->charge += size;
    compositor.input->queued += size;
    repeat_values (keyboard, &event->repeat_rate, &event->repeat_delay);
    return TRUE;

fail:
    mb_client_disconnect (client);
    return FALSE;
}

Bool
mb_input_observe_write (MbClient *client, const void *data, size_t size)
{
    const xkbAnyEvent *notification = data;
    struct MbSeat *seat;
    DeviceIntPtr keyboard;
    struct InputEvent *event;

    if (!compositor.input || client != compositor.bridge_client ||
        size != sizeof (xEvent) || notification->type != XkbEventBase)
        return TRUE;
    seat = find_seat (notification->deviceID);
    if (!seat)
        return TRUE;
    if (notification->xkbType == XkbStateNotify)
    {
        const xkbStateNotify *state = data;

        event = queue_event (client, seat, INPUT_STATE, 0);
        if (!event)
            return FALSE;
        event->modifiers =
            (struct Modifiers){ state->baseMods, state->latchedMods,
                                state->lockedMods, state->group };
        return TRUE;
    }
    if (dixLookupDevice (&keyboard, seat->keyboard_id, client->native,
                         DixGetAttrAccess) != Success ||
        !keyboard->key || !keyboard->key->xkbInfo)
        return TRUE;
    switch (notification->xkbType)
    {
    case XkbNewKeyboardNotify:
    case XkbMapNotify:
    case XkbNamesNotify:
    case XkbCompatMapNotify:
        return queue_keymap (client, seat, keyboard);
    case XkbControlsNotify:
        event = queue_event (client, seat, INPUT_CONTROLS, 0);
        if (!event)
            return FALSE;
        repeat_values (keyboard, &event->repeat_rate, &event->repeat_delay);
        break;
    }
    return TRUE;
}

static void
track_scroll_sample (struct MbSeat *seat, ClientPtr client,
                     const xXIRawEvent *event, size_t size)
{
    struct ScrollSample *sample = &seat->scroll;
    const unsigned char *mask = (const unsigned char *)(event + 1);
    size_t mask_bytes = event->valuators_len * sizeof (CARD32);
    DeviceIntPtr source;
    ValuatorClassPtr valuators;

    sample->source = 0;
    sample->delivered = 0;
    if (mask_bytes > size - sizeof (*event) ||
        (event->flags & XIPointerEmulated) ||
        dixLookupDevice (&source, event->sourceid, client, DixGetAttrAccess) !=
            Success ||
        source->xinput_type != compositor.input->touchpad_type)
        return;
    valuators = source->valuator;
    if (!valuators)
        return;

    sample->time = event->time;
    sample->axis[WL_POINTER_AXIS_VERTICAL_SCROLL] = valuators->v_scroll_axis;
    sample->axis[WL_POINTER_AXIS_HORIZONTAL_SCROLL] = valuators->h_scroll_axis;
    for (unsigned int i = 0; i < SCROLL_AXIS_COUNT; i++)
    {
        int axis = sample->axis[i];

        if (axis < 0 || axis >= valuators->numAxes ||
            (size_t)axis >= mask_bytes * CHAR_BIT ||
            !XIMaskIsSet (mask, axis) ||
            !valuators->axes[axis].scroll.increment)
        {
            sample->axis[i] = -1;
            continue;
        }
        /* Raw delivery precedes the update of the source's XI2 position. */
        sample->source = event->sourceid;
        sample->position[i] = valuators->axisVal[axis];
        sample->increment[i] = valuators->axes[axis].scroll.increment;
    }
}

static void
capture_scroll (struct MbSeat *seat, const xXIDeviceEvent *motion,
                struct InputEvent *event)
{
    struct ScrollSample *sample = &seat->scroll;
    size_t buttons = motion->buttons_len * sizeof (CARD32);
    size_t mask_bytes = motion->valuators_len * sizeof (CARD32);
    const unsigned char *mask;
    size_t payload = event->size - sizeof (*motion);
    size_t value = 0;

    if (motion->sourceid != sample->source || motion->time != sample->time ||
        sample->delivered || buttons + mask_bytes > payload)
        return;
    mask = (const unsigned char *)(motion + 1) + buttons;
    payload -= buttons + mask_bytes;
    for (size_t axis = 0; axis < mask_bytes * CHAR_BIT && axis < MAX_VALUATORS;
         axis++)
    {
        FP3232 position;

        if (!XIMaskIsSet (mask, axis))
            continue;
        if (value >= payload / sizeof (position))
            break;
        memcpy (&position, mask + mask_bytes + value++ * sizeof (position),
                sizeof (position));
        for (unsigned int i = 0; i < SCROLL_AXIS_COUNT; i++)
        {
            if (sample->axis[i] != (int)axis)
                continue;
            double current =
                position.integral + (double)position.frac / FIXED_32_ONE;
            double delta = (current - sample->position[i]) /
                           sample->increment[i] * SCROLL_STEP;

            event->scroll_delta[i] = input_fixed (delta);
            if (event->scroll_delta[i])
                sample->delivered |= 1U << i;
        }
    }
}

static void
native_event (CallbackListPtr *callbacks, void *closure, void *data)
{
    EventInfoRec *info = data;
    const xXIGenericDeviceEvent *generic = (const void *)info->events;
    MbClient *client;
    struct MbSeat *seat;
    struct InputEvent *event;
    size_t size;

    if (info->count != 1 || generic->type != GenericEvent ||
        generic->extension != compositor.input->xi_opcode ||
        generic->length >
            (INPUT_QUEUE_LIMIT - sizeof (xEvent)) / sizeof (CARD32))
        return;
    size = sizeof (xEvent) + generic->length * sizeof (CARD32);
    wl_list_for_each (client, &compositor.clients, link)
    {
        if (client->native == info->client)
            break;
    }
    if (&client->link == &compositor.clients || client->failed)
        return;
    if (generic->evtype == XI_HierarchyChanged &&
        size >= sizeof (xXIHierarchyEvent))
    {
        const xXIHierarchyEvent *hierarchy = (const void *)generic;
        const xXIHierarchyInfo *devices = (const void *)(hierarchy + 1);
        unsigned int i;

        if (hierarchy->num_info >
            (size - sizeof (*hierarchy)) / sizeof (*devices))
            return;
        for (i = 0; i < hierarchy->num_info; i++)
        {
            if (!(devices[i].flags & (XIMasterRemoved | XIDeviceDisabled)))
                continue;
            seat = find_seat (devices[i].deviceid);
            if (seat)
                seat->retire_pending = TRUE;
        }
        return;
    }
    seat = find_seat (generic->deviceid);
    if (!seat)
        return;
    if (generic->evtype == XI_RawMotion && size >= sizeof (xXIRawEvent))
    {
        if (client == compositor.bridge_client)
            track_scroll_sample (seat, client->native, (const void *)generic,
                                 size);
        return;
    }
    if (generic->evtype == XI_DeviceChanged)
    {
        DeviceIntPtr keyboard;

        if (generic->deviceid == seat->keyboard_id &&
            dixLookupDevice (&keyboard, seat->keyboard_id, client->native,
                             DixGetAttrAccess) == Success &&
            keyboard->key && keyboard->key->xkbInfo)
            queue_keymap (client, seat, keyboard);
        return;
    }
    if (generic->evtype < XI_KeyPress || generic->evtype > XI_FocusOut)
        return;
    event = queue_event (client, seat, INPUT_XI, size);
    if (!event)
        return;
    memcpy (event->data, generic, size);
    if (generic->evtype == XI_Motion && size >= sizeof (xXIDeviceEvent))
        capture_scroll (seat, (const void *)generic, event);
    if (generic->evtype == XI_ButtonPress && size >= sizeof (xXIDeviceEvent))
    {
        const xXIDeviceEvent *button = (const void *)generic;
        unsigned int axis = button->detail <= X11_SCROLL_DOWN
                                ? WL_POINTER_AXIS_VERTICAL_SCROLL
                                : WL_POINTER_AXIS_HORIZONTAL_SCROLL;

        if (button->detail >= X11_SCROLL_UP &&
            button->detail <= X11_SCROLL_RIGHT &&
            (button->flags & XIPointerEmulated) &&
            button->sourceid == seat->scroll.source &&
            button->time == seat->scroll.time &&
            (seat->scroll.delivered & (1U << axis)))
        {
            free_event (event);
            return;
        }
    }
    if ((seat->drag_owner == client->lifetime ||
         (seat->popup_grab && seat->popup_grab->client == client)) &&
        generic->evtype >= XI_ButtonPress && generic->evtype <= XI_Motion)
    {
        DeviceIntPtr pointer;

        if (dixLookupDevice (&pointer, seat->pointer_id, client->native,
                             DixGetAttrAccess) == Success)
        {
            MbSurface *root = root_for_window (GetSpriteWindow (pointer));

            WindowPtr native = GetSpriteWindow (pointer);

            event->native_window = native ? native->drawable.id : None;
            event->redirected_pointer = TRUE;
            event->target_client = root ? root->client->lifetime : 0;
            event->target_window = root ? root->window.id : None;
            event->target_screen =
                pointer->spriteInfo->sprite->hotPhys.pScreen->myNum;
        }
    }
    if (generic->evtype == XI_FocusIn)
    {
        DeviceIntPtr keyboard;

        if (dixLookupDevice (&keyboard, seat->keyboard_id, client->native,
                             DixGetAttrAccess) == Success &&
            keyboard->key)
            memcpy (event->keys, keyboard->key->down, sizeof (event->keys));
    }
}

static void
retire_seat (struct MbSeat *seat)
{
    struct InputResource *resource;
    struct PointerConstraint *constraint, *next;

    wl_list_for_each_safe (constraint, next, &seat->constraints, seat_link)
    {
        constraint_deactivate (constraint, TRUE);
        constraint_detach (constraint);
    }
    pointer_focus (seat, NULL, 0, 0);
    keyboard_focus (seat, NULL, NULL);
    seat->grab_focus = seat->pointer_root = NULL;
    seat->button_count = 0;
    seat->capabilities = 0;
    seat->removed = TRUE;
    if (seat->popup_grab)
        mb_xdg_dismiss_grab (seat->popup_grab);
    mb_data_seat_removed (seat->lifetime);
    mb_text_input_seat_removed (seat->lifetime);
    repeat_changed (seat, 0, seat->repeat_delay);
    wl_global_remove (seat->global);
    wl_list_for_each (resource, &seat->resources, link)
    {
        if (resource->kind == RESOURCE_SEAT && !resource->client->failed)
            wl_seat_send_capabilities (resource->resource, 0);
    }
    if (seat->keyboard_subscription && compositor.bridge_client->native)
        FreeResource (seat->keyboard_subscription, RT_NONE);
    seat->keyboard_subscription = None;
    if (seat->keymap_fd != INVALID_KEYMAP_FD)
        close (seat->keymap_fd);
    seat->keymap_fd = INVALID_KEYMAP_FD;
}

static wl_fixed_t
input_fixed (double value)
{
    const double scale = wl_fixed_from_int (1);

    if (!isfinite (value))
        return 0;
    if (value >= INT32_MAX / scale)
        return INT32_MAX;
    if (value <= INT32_MIN / scale)
        return INT32_MIN;
    return wl_fixed_from_double (value);
}

static void
native_relative_motion (CallbackListPtr *callbacks, void *closure, void *data)
{
    const RelativeMotionInfoRec *motion = data;
    DeviceIntPtr pointer = motion->device;
    struct MbSeat *seat = find_seat (pointer->id);
    GrabPtr grab = pointer->deviceGrab.grab;
    MbSurface *root = NULL;
    struct InputEvent *event;
    uint64_t now_ms;
    int32_t offset_ms;

    if (!seat || !seat->relative_pointers || seat->retire_pending)
        return;
    if (!grab)
    {
        root = root_for_window (GetSpriteWindow (pointer));
        if (!root)
            return;
    }

    event = queue_event (compositor.bridge_client, seat, INPUT_RELATIVE_MOTION,
                         sizeof (struct RelativeMotion));
    if (!event)
        return;

    /* Recover the full timestamp from the wrapping millisecond event clock. */
    now_ms = GetTimeInMicros () / MICROSECONDS_PER_MILLISECOND;
    offset_ms = (int32_t)(motion->time - (uint32_t)now_ms);
    struct RelativeMotion relative = {
        .time = (now_ms + offset_ms) * MICROSECONDS_PER_MILLISECOND,
        .dx = input_fixed (motion->dx),
        .dy = input_fixed (motion->dy),
        .dx_unaccel = input_fixed (motion->dx_unaccel),
        .dy_unaccel = input_fixed (motion->dy_unaccel),
        .grab_client = grab ? CLIENT_ID (grab->resource) : 0,
    };

    event->target_client = root ? root->client->lifetime : 0;
    event->target_window = root ? root->window.id : None;
    memcpy (event->data, &relative, sizeof (relative));
}

static MbSurface *
root_for_window (WindowPtr window)
{
    while (window && window != PointerRootWin && window != FollowKeyboardWin)
    {
        MbSurface *surface;

        wl_list_for_each (surface, &compositor.surfaces, link)
        {
            if (surface->window.id == window->drawable.id &&
                surface->role != MB_ROLE_DRAG_ICON &&
                surface->role != MB_ROLE_CURSOR && window->realized &&
                surface->content && mb_subsurface_root (surface) == surface)
                return surface;
        }
        window = window->parent;
    }
    return NULL;
}

static Bool
create_seat (DeviceIntPtr pointer, DeviceIntPtr keyboard)
{
    struct MbSeat *seat = calloc (1, sizeof (*seat));
    XkbInterestPtr interest;
    XkbStatePtr state;
    ClientPtr bridge = compositor.bridge_client->native;

    if (!seat)
        return FALSE;
    wl_list_init (&seat->resources);
    wl_list_init (&seat->constraints);
    seat->pointer_id = pointer->id;
    seat->keyboard_id = keyboard->id;
    seat->lifetime = ++next_seat_lifetime;
    seat->seen = TRUE;
    seat->capabilities = WL_SEAT_CAPABILITY_POINTER;
    snprintf (seat->name, sizeof (seat->name), SEAT_NAME_FORMAT, pointer->id,
              keyboard->id);
    seat->keymap_fd = mb_keymap_create (keyboard, &seat->keymap_size);
    if (seat->keymap_fd != INVALID_KEYMAP_FD)
    {
        XID id = FakeClientID (bridge->index);

        interest = XkbAddClientResource ((DevicePtr)keyboard, bridge, id);
        if (!interest)
            goto fail;
        if (!AddResource (id, RT_XKBCLIENT, keyboard))
            goto fail;
        seat->keyboard_subscription = id;
        interest->stateNotifyMask = XkbAllStateComponentsMask;
        interest->ctrlsNotifyMask = XkbAllControlsMask;
        interest->namesNotifyMask = XkbAllNamesMask;
        interest->compatNotifyMask = XkbAllCompatMask;
        seat->capabilities |= WL_SEAT_CAPABILITY_KEYBOARD;
        repeat_values (keyboard, &seat->repeat_rate, &seat->repeat_delay);
        state = &keyboard->key->xkbInfo->state;
        seat->modifiers =
            (struct Modifiers){ state->base_mods, state->latched_mods,
                                state->locked_mods, state->group };
    }
    seat->global = wl_global_create (compositor.wl_display, &wl_seat_interface,
                                     SEAT_VERSION, seat, bind_seat);
    if (!seat->global)
        goto fail;
    seat->had_capabilities = seat->capabilities;
    wl_list_insert (compositor.input->seats.prev, &seat->link);
    seat->pointer_root = root_for_window (GetSpriteWindow (pointer));
    if (seat->pointer_root)
    {
        WindowPtr window =
            mb_window_get (&seat->pointer_root->window, DixGetAttrAccess);

        if (window)
        {
            seat->root_pointer_x = pointer->spriteInfo->sprite->hot.x;
            seat->root_pointer_y = pointer->spriteInfo->sprite->hot.y;
            pointer_motion (seat, seat->pointer_root,
                            seat->root_pointer_x - window->drawable.x +
                                seat->pointer_root->scene_x,
                            seat->root_pointer_y - window->drawable.y +
                                seat->pointer_root->scene_y,
                            GetTimeInMillis (), FALSE);
        }
    }
    if (keyboard->focus && keyboard->key)
    {
        MbSurface *focus = keyboard->focus->win == PointerRootWin
                               ? seat->pointer_root
                               : root_for_window (keyboard->focus->win);

        keyboard_focus (seat, focus, keyboard->key->down);
    }
    return TRUE;

fail:
    if (seat->keyboard_subscription)
        FreeResource (seat->keyboard_subscription, RT_NONE);
    if (seat->keymap_fd != INVALID_KEYMAP_FD)
        close (seat->keymap_fd);
    free (seat);
    return FALSE;
}

static void
reconcile_seats (void)
{
    struct MbSeat *seat;
    DeviceIntPtr pointer, keyboard;

    wl_list_for_each (seat, &compositor.input->seats, link)
    {
        if (seat->retire_pending && !seat->removed)
            retire_seat (seat);
        seat->seen = FALSE;
    }
    for (pointer = inputInfo.devices; pointer; pointer = pointer->next)
    {
        if (pointer->type != MASTER_POINTER)
            continue;
        keyboard = GetMaster (pointer, MASTER_KEYBOARD);
        if (!keyboard)
            continue;
        seat = find_seat (pointer->id);
        if (seat && seat->keyboard_id != keyboard->id)
        {
            retire_seat (seat);
            seat = NULL;
        }
        if (seat)
            seat->seen = TRUE;
        else if (!create_seat (pointer, keyboard))
            mb_client_disconnect (compositor.bridge_client);
    }
    wl_list_for_each (seat, &compositor.input->seats, link)
    {
        if (!seat->removed && !seat->seen)
            retire_seat (seat);
    }
}

static MbSurface *
hit_surface (MbSurface *root, double x, double y, MbSurface *grab,
             wl_fixed_t *surface_x, wl_fixed_t *surface_y)
{
    MbSceneIterator iterator = { .root = root, .surface = root };
    MbSurface *surface, *hit = NULL;

    while ((surface = mb_scene_next (&iterator)))
    {
        double local_x = x - iterator.x;
        double local_y = y - iterator.y;

        if (grab ? surface != grab
                 : local_x < 0 || local_y < 0 || local_x >= surface->width ||
                       local_y >= surface->height ||
                       (!surface->input_default &&
                        !pixman_region32_contains_point (
                            &surface->input, local_x, local_y, NULL)))
            continue;
        hit = surface;
        *surface_x = wl_fixed_from_double (local_x);
        *surface_y = wl_fixed_from_double (local_y);
    }
    return hit;
}

static MbDragPosition
drag_position (MbSurface *root, ScreenPtr screen, double x, double y,
               uint32_t time)
{
    MbDragPosition position = {
        .screen = screen, .root_x = x, .root_y = y, .time = time
    };
    WindowPtr window =
        root ? mb_window_get (&root->window, DixGetAttrAccess) : NULL;

    if (window && window->realized && root->content)
        position.surface =
            hit_surface (root, x - window->drawable.x + root->scene_x,
                         y - window->drawable.y + root->scene_y, NULL,
                         &position.x, &position.y);
    return position;
}

uint64_t
mb_input_drag_seat (ClientPtr client)
{
    struct MbSeat *seat;
    DeviceIntPtr pointer = PickPointer (client);

    wl_list_for_each (seat, &compositor.input->seats, link)
    {
        if (!seat->removed && pointer && seat->pointer_id == pointer->id)
            return seat->lifetime;
    }
    return 0;
}

MbDragPosition
mb_input_drag_position (MbSurface *root, int32_t x, int32_t y, uint32_t time)
{
    MbDragPosition position =
        drag_position (root, root->window.screen, x, y, time);

    position.native = root->window.id;
    return position;
}

static Bool
grab_seat_device (ClientPtr client, DeviceIntPtr device, Window window,
                  Bool keyboard, Window confine)
{
    unsigned char events[XIMaskLen (XI_LASTEVENT)] = { 0 };
    unsigned char empty[sizeof (events)] = { 0 };
    unsigned char *masks[XIAllMasterDevices + 1] = { [XIAllDevices] = empty,
                                                     [XIAllMasterDevices] =
                                                         events };
    XI2Mask xi2mask = { .masks = masks,
                        .nmasks = ARRAY_SIZE (masks),
                        .mask_size = sizeof (events) };
    GrabMask mask = { .xi2mask = &xi2mask };
    CARD8 status;

    if (keyboard)
    {
        XISetMask (events, XI_KeyPress);
        XISetMask (events, XI_KeyRelease);
    }
    else
    {
        XISetMask (events, XI_ButtonPress);
        XISetMask (events, XI_ButtonRelease);
        XISetMask (events, XI_Motion);
    }
    return GrabDevice (client, device, GrabModeAsync, GrabModeAsync, window,
                       FALSE, CurrentTime, &mask, XI2, None, confine,
                       &status) == Success &&
           status == GrabSuccess;
}

static RegionPtr
constraint_shape (struct PointerConstraint *constraint, MbSurface *root,
                  WindowPtr native, int64_t *offset_x, int64_t *offset_y)
{
    MbSurface *surface = constraint->surface;
    MbSceneIterator iterator = { .root = root, .surface = root };
    MbSurface *node;
    pixman_region32_t region;
    RegionPtr shape = NULL;
    BoxPtr boxes = NULL;
    int count, used = 0;
    ScreenPtr screen = native->drawable.pScreen;
    const int left = max (0, -native->drawable.x);
    const int top = max (0, -native->drawable.y);
    const int right =
        min (native->drawable.width, screen->width - native->drawable.x);
    const int bottom =
        min (native->drawable.height, screen->height - native->drawable.y);

    while ((node = mb_scene_next (&iterator)) && node != surface)
        continue;
    if (!node || left >= right || top >= bottom)
        return NULL;

    *offset_x = iterator.x - root->scene_x;
    *offset_y = iterator.y - root->scene_y;
    pixman_region32_init_rect (&region, 0, 0, surface->width, surface->height);
    if ((!surface->input_default &&
         !pixman_region32_intersect (&region, &region, &surface->input)) ||
        (!constraint->region_default &&
         !pixman_region32_intersect (&region, &region, &constraint->region)))
        goto out;
    pixman_box32_t *rects = pixman_region32_rectangles (&region, &count);

    if (!count)
        goto out;
    boxes = calloc (count, sizeof (*boxes));
    if (!boxes)
        goto out;
    for (int i = 0; i < count; i++)
    {
        int64_t x1 = max (left, rects[i].x1 + *offset_x);
        int64_t y1 = max (top, rects[i].y1 + *offset_y);
        int64_t x2 = min (right, rects[i].x2 + *offset_x);
        int64_t y2 = min (bottom, rects[i].y2 + *offset_y);

        if (x1 < x2 && y1 < y2)
            boxes[used++] = (BoxRec){ x1, y1, x2, y2 };
    }
    if (used)
    {
        shape = RegionCreate (NULL, 0);
        if (shape && !RegionInitBoxes (shape, boxes, used))
        {
            RegionDestroy (shape);
            shape = NULL;
        }
    }

out:
    free (boxes);
    pixman_region32_fini (&region);
    return shape;
}

static WindowPtr
constraint_window (WindowPtr parent, ClientPtr client)
{
    XID id = FakeClientID (client->index);
    XID override = TRUE;
    int error;
    WindowPtr window = CreateWindow (id, parent, 0, 0, parent->drawable.width,
                                     parent->drawable.height, 0, InputOnly,
                                     CWOverrideRedirect, &override, 0, client,
                                     CopyFromParent, &error);

    if (!window || !AddResource (id, RT_WINDOW, window))
        return NULL;
    if (!MakeWindowOptional (window))
        goto fail;
    window->optional->inputShape = RegionCreate (NULL, 0);
    if (!window->optional->inputShape)
        goto fail;
    return window;

fail:
    FreeResource (id, RT_NONE);
    return NULL;
}

static void
update_constraint (struct MbSeat *seat)
{
    struct PointerConstraint *constraint = seat->constraint;
    MbSurface *root, *surface = seat->pointer_focus;
    WindowPtr native, window = NULL;
    DeviceIntPtr pointer;
    ClientPtr client;
    RegionPtr shape = NULL;
    GrabPtr grab;
    int64_t dx, dy, x, y;

    if (seat->popup_grab || seat->drag_owner || !surface ||
        wl_list_empty (&surface->constraints))
        goto deactivate;
    if (!constraint)
    {
        wl_list_for_each (constraint, &surface->constraints, surface_link)
        {
            if (constraint->seat == seat)
                break;
        }
        if (&constraint->surface_link == &surface->constraints)
            return;
    }
    root = mb_subsurface_root (surface);
    client = surface->client->native;
    if (constraint->surface != surface || !root ||
        seat->keyboard_focus != root || !client || surface->client->failed)
        goto deactivate;
    native = mb_window_get (&root->window, DixManageAccess);
    if (!native || !native->realized ||
        dixLookupDevice (&pointer, seat->pointer_id, client, DixGrabAccess) !=
            Success)
        goto deactivate;
    grab = pointer->deviceGrab.grab;
    if (constraint->window)
    {
        if (!constraint_owns_grab (seat, grab) ||
            grab->confineTo->parent != native)
            goto deactivate;
        window = grab->confineTo;
    }
    else if (grab || root_for_window (GetSpriteWindow (pointer)) != root)
        return;

    shape = constraint_shape (constraint, root, native, &dx, &dy);
    if (!shape)
        goto deactivate;
    if (window && constraint->locked)
    {
        x = constraint->x + dx;
        y = constraint->y + dy;
    }
    else
    {
        x = pointer->spriteInfo->sprite->hot.x - native->drawable.x;
        y = pointer->spriteInfo->sprite->hot.y - native->drawable.y;
    }
    if (x < 0 || y < 0 || x >= native->drawable.width ||
        y >= native->drawable.height ||
        !RegionContainsPoint (shape, x, y, NULL))
        goto deactivate;
    if (constraint->locked)
    {
        BoxRec point = { x, y, x + 1, y + 1 };

        RegionReset (shape, &point);
    }

    if (!window)
    {
        wl_fixed_t sx, sy;

        if (hit_surface (root, x + root->scene_x, y + root->scene_y, NULL, &sx,
                         &sy) != surface)
            goto deactivate;
        window = constraint_window (native, client);
        if (!window)
            goto deactivate;
        window->optional->boundingShape = shape;
        native->drawable.pScreen->SetShape (window, ShapeBounding);
        if (MapWindow (window, client) != Success ||
            !grab_seat_device (client, pointer, native->drawable.id, FALSE,
                               window->drawable.id))
        {
            FreeResource (window->drawable.id, RT_NONE);
            return;
        }
        constraint->x = x - dx;
        constraint->y = y - dy;
        constraint->window = window->drawable.id;
        seat->constraint = constraint;
        if (constraint->locked)
            zwp_locked_pointer_v1_send_locked (constraint->resource);
        else
            zwp_confined_pointer_v1_send_confined (constraint->resource);
        return;
    }

    if (window->drawable.width != native->drawable.width ||
        window->drawable.height != native->drawable.height)
    {
        XID size[] = { native->drawable.width, native->drawable.height };

        if (ConfigureWindow (window, CWWidth | CWHeight, size, client) !=
            Success)
            goto deactivate;
    }
    if (!RegionEqual (shape, window->optional->boundingShape))
    {
        RegionDestroy (window->optional->boundingShape);
        window->optional->boundingShape = shape;
        native->drawable.pScreen->SetShape (window, ShapeBounding);
    }
    else
        RegionDestroy (shape);
    return;

deactivate:
    if (shape)
        RegionDestroy (shape);
    if (seat->constraint)
        constraint_deactivate (seat->constraint, TRUE);
}

uint64_t
mb_input_begin_popup (struct wl_resource *resource, MbSurface *popup,
                      MbSurface *parent, Bool nested, uint32_t serial)
{
    uint64_t id = mb_input_seat_id (resource);
    struct MbSeat *seat = find_seat_id (id);
    struct InputSerial *action = NULL;
    DeviceIntPtr pointer, keyboard;
    ClientPtr client = popup->client->native;
    unsigned int i;

    if (!seat || seat->removed || seat->retire_pending || seat->drag_owner ||
        (nested ? seat->popup_grab != parent : seat->popup_grab != NULL))
        return 0;
    for (i = 0; i < INPUT_SERIAL_LIMIT; i++)
    {
        struct InputSerial *entry = &seat->serials[i];

        if (entry->serial == serial &&
            entry->client == popup->client->lifetime &&
            entry->action_window == parent->window.id)
        {
            action = entry;
            break;
        }
    }
    if (nested)
    {
        if (!action && serial != seat->popup_serial)
            return 0;
    }
    else
    {
        Window root = popup->window.screen->root->drawable.id;

        if (!action)
            return 0;
        if (seat->constraint)
            constraint_deactivate (seat->constraint, TRUE);
        if (dixLookupDevice (&pointer, seat->pointer_id, client,
                             DixGrabAccess) != Success ||
            dixLookupDevice (&keyboard, seat->keyboard_id, client,
                             DixGrabAccess) != Success ||
            !grab_seat_device (client, keyboard, root, TRUE, None))
            return 0;
        if (!grab_seat_device (client, pointer, root, FALSE, None))
        {
            keyboard->deviceGrab.DeactivateGrab (keyboard);
            return 0;
        }
        seat->popup_serial = serial;
    }
    if (action)
        action->action_window = None;
    seat->popup_grab = popup;
    return id;
}

void
mb_input_popup_mapped (uint64_t id, MbSurface *popup)
{
    struct MbSeat *seat = find_seat_id (id);
    DeviceIntPtr keyboard;

    if (seat && !seat->removed && seat->popup_grab == popup &&
        dixLookupDevice (&keyboard, seat->keyboard_id, popup->client->native,
                         DixGetAttrAccess) == Success &&
        keyboard->key)
        keyboard_focus (seat, popup, keyboard->key->down);
}

void
mb_input_end_popup (uint64_t id, MbSurface *popup, MbSurface *parent)
{
    struct MbSeat *seat = find_seat_id (id);
    ClientPtr client = popup->client->native;
    DeviceIntPtr pointer, keyboard;

    if (!seat || seat->popup_grab != popup)
        return;
    seat->popup_grab = parent;
    if (parent)
    {
        mb_input_popup_mapped (id, parent);
        return;
    }
    seat->popup_serial = 0;
    if (!client)
        return;
    if (dixLookupDevice (&pointer, seat->pointer_id, client, DixGrabAccess) ==
            Success &&
        pointer->deviceGrab.grab &&
        CLIENT_ID (pointer->deviceGrab.grab->resource) == client->index)
        pointer->deviceGrab.DeactivateGrab (pointer);
    if (dixLookupDevice (&keyboard, seat->keyboard_id, client,
                         DixGrabAccess) == Success)
    {
        MbSurface *focus = NULL;

        if (keyboard->deviceGrab.grab &&
            CLIENT_ID (keyboard->deviceGrab.grab->resource) == client->index)
            keyboard->deviceGrab.DeactivateGrab (keyboard);
        if (!seat->removed && keyboard->focus)
            focus = root_for_window (keyboard->focus->win);
        if (focus != popup)
            keyboard_focus (seat, focus,
                            keyboard->key ? keyboard->key->down : NULL);
    }
}

Bool
mb_input_begin_drag (uint64_t id, MbSurface *origin, uint32_t serial,
                     MbDragPosition *position)
{
    struct MbSeat *seat = find_seat_id (id);
    DeviceIntPtr pointer;
    GrabPtr grab;
    MbSurface *root;

    if (!seat || seat->removed || seat->retire_pending || seat->drag_owner ||
        seat->popup_grab || seat->grab_focus != origin ||
        !seat->button_count || serial != seat->button_serial ||
        dixLookupDevice (&pointer, seat->pointer_id, origin->client->native,
                         DixGrabAccess) != Success)
        return FALSE;
    grab = pointer->deviceGrab.grab;
    if (!grab ||
        (!pointer->deviceGrab.implicitGrab &&
         !constraint_owns_grab (seat, grab)) ||
        grab->grabtype != XI2 ||
        CLIENT_ID (grab->resource) != origin->client->native->index)
        return FALSE;
    seat->drag_screen = pointer->spriteInfo->sprite->hotPhys.pScreen;
    if (seat->constraint)
        constraint_deactivate (seat->constraint, TRUE);
    if (!grab_seat_device (origin->client->native, pointer,
                           seat->drag_screen->root->drawable.id, FALSE, None))
        return FALSE;
    if (!pointer->button || !pointer->button->buttonsDown)
    {
        pointer->deviceGrab.DeactivateGrab (pointer);
        return FALSE;
    }
    seat->drag_owner = origin->client->lifetime;
    seat->drag_enter_serial = seat->enter_serial;
    seat->root_pointer_x = pointer->spriteInfo->sprite->hot.x;
    seat->root_pointer_y = pointer->spriteInfo->sprite->hot.y;
    pointer_focus (seat, NULL, 0, 0);
    seat->pointer_root = NULL;
    root = root_for_window (GetSpriteWindow (pointer));
    *position = drag_position (root, seat->drag_screen, seat->root_pointer_x,
                               seat->root_pointer_y, GetTimeInMillis ());
    WindowPtr native = GetSpriteWindow (pointer);

    position->native = native ? native->drawable.id : None;
    return TRUE;
}

void
mb_input_end_drag (uint64_t id)
{
    struct MbSeat *seat = find_seat_id (id);
    MbClient *client;
    DeviceIntPtr pointer;

    if (!seat || !seat->drag_owner)
        return;
    client = mb_client_lookup (seat->drag_owner);
    seat->drag_owner = 0;
    if (client &&
        dixLookupDevice (&pointer, seat->pointer_id, client->native,
                         DixGrabAccess) == Success &&
        pointer->deviceGrab.grab &&
        CLIENT_ID (pointer->deviceGrab.grab->resource) ==
            client->native->index)
        pointer->deviceGrab.DeactivateGrab (pointer);
    seat->drag_screen = NULL;
    seat->grab_focus = NULL;
    seat->button_count = 0;
    memset (seat->buttons, 0, sizeof (seat->buttons));
    clear_cursor (seat);
}

static void
pointer_motion (struct MbSeat *seat, MbSurface *root, double x, double y,
                uint32_t time, Bool motion)
{
    struct InputResource *input;
    MbSurface *surface;
    wl_fixed_t sx = 0, sy = 0;

    if (root && seat->constraint && seat->constraint->locked &&
        mb_subsurface_root (seat->constraint->surface) == root)
        return;
    surface = root ? hit_surface (root, x, y,
                                  seat->button_count ? seat->grab_focus : NULL,
                                  &sx, &sy)
                   : NULL;
    if (seat->button_count && !surface)
    {
        seat->grab_focus = NULL;
        seat->button_count = 0;
        memset (seat->buttons, 0, sizeof (seat->buttons));
    }
    if (seat->pointer_focus != surface)
        pointer_focus (seat, surface, sx, sy);
    else if (surface &&
             (motion || seat->pointer_x != sx || seat->pointer_y != sy))
    {
        seat->pointer_x = sx;
        seat->pointer_y = sy;
        wl_list_for_each (input, &seat->resources, link)
        {
            if (input->kind == RESOURCE_POINTER &&
                input->client == surface->client && !input->client->failed)
            {
                wl_pointer_send_motion (input->resource, time, sx, sy);
                send_pointer_frame (input);
            }
        }
    }
}

static void
pointer_button (struct MbSeat *seat, unsigned int detail, Bool pressed,
                uint32_t time)
{
    struct InputResource *input;
    uint32_t serial, button;
    Bool wheel = detail >= X11_SCROLL_UP && detail <= X11_SCROLL_RIGHT;

    if (!seat->pointer_focus || detail >= KEYCODE_COUNT || !detail)
        return;
    if (wheel && !pressed)
        return;
    serial = wl_display_next_serial (compositor.wl_display);
    if (!wheel)
    {
        if (pressed == !!BitIsOn (seat->buttons, detail))
            return;
        if (pressed)
        {
            SetBit (seat->buttons, detail);
            if (!seat->button_count++)
                seat->grab_focus = seat->pointer_focus;
            seat->button_serial = serial;
            seat->grab_button = detail;
        }
        else
        {
            ClearBit (seat->buttons, detail);
            if (seat->button_count)
                seat->button_count--;
        }
    }
    button = detail == X11_LEFT_BUTTON     ? BTN_LEFT
             : detail == X11_MIDDLE_BUTTON ? BTN_MIDDLE
             : detail == X11_RIGHT_BUTTON
                 ? BTN_RIGHT
                 : BTN_SIDE + detail - X11_SIDE_BUTTON;
    wl_list_for_each (input, &seat->resources, link)
    {
        if (input->kind != RESOURCE_POINTER ||
            input->client != seat->pointer_focus->client ||
            input->client->failed)
            continue;
        if (wheel)
        {
            uint32_t axis = detail <= X11_SCROLL_DOWN
                                ? WL_POINTER_AXIS_VERTICAL_SCROLL
                                : WL_POINTER_AXIS_HORIZONTAL_SCROLL;
            int direction =
                detail == X11_SCROLL_UP || detail == X11_SCROLL_LEFT ? -1 : 1;

            if (wl_resource_get_version (input->resource) >=
                WL_POINTER_AXIS_SOURCE_SINCE_VERSION)
            {
                wl_pointer_send_axis_source (input->resource,
                                             WL_POINTER_AXIS_SOURCE_WHEEL);
                wl_pointer_send_axis_discrete (input->resource, axis,
                                               direction);
            }
            wl_pointer_send_axis (input->resource, time, axis,
                                  wl_fixed_from_int (direction * SCROLL_STEP));
        }
        else
        {
            MbSurface *root = mb_subsurface_root (seat->pointer_focus);

            record_serial (seat, input->client, serial,
                           root ? root->window.id : None);
            wl_pointer_send_button (input->resource, serial, time, button,
                                    pressed
                                        ? WL_POINTER_BUTTON_STATE_PRESSED
                                        : WL_POINTER_BUTTON_STATE_RELEASED);
        }
        send_pointer_frame (input);
    }
    if (!seat->button_count)
        seat->grab_focus = NULL;
}

static void
pointer_scroll (struct MbSeat *seat, const wl_fixed_t *deltas, uint32_t time)
{
    struct InputResource *input;

    if (!seat->pointer_focus)
        return;
    wl_list_for_each (input, &seat->resources, link)
    {
        if (input->kind != RESOURCE_POINTER || input->client->failed ||
            input->client != seat->pointer_focus->client)
            continue;
        if (wl_resource_get_version (input->resource) >=
            WL_POINTER_AXIS_SOURCE_SINCE_VERSION)
            wl_pointer_send_axis_source (input->resource,
                                         WL_POINTER_AXIS_SOURCE_CONTINUOUS);
        for (uint32_t axis = 0; axis < SCROLL_AXIS_COUNT; axis++)
        {
            if (deltas[axis])
                wl_pointer_send_axis (input->resource, time, axis,
                                      deltas[axis]);
        }
        send_pointer_frame (input);
    }
}

static void
keyboard_key (struct MbSeat *seat, const xXIDeviceEvent *event)
{
    struct InputResource *input;
    unsigned int key = event->detail;
    Bool pressed = event->evtype == XI_KeyPress;
    uint32_t serial;

    if (seat->drag_owner && key == KEY_ESC + XORG_KEYCODE_OFFSET && pressed)
    {
        mb_data_drag_cancel (seat->lifetime);
        return;
    }
    if (key < XORG_KEYCODE_OFFSET || key >= KEYCODE_COUNT ||
        (event->flags & XIKeyRepeat))
        return;
    if (BitIsOn (seat->input_method_keys, key))
    {
        if (!pressed)
        {
            ClearBit (seat->input_method_keys, key);
            if (BitIsOn (seat->input_method_releases, key))
            {
                ClearBit (seat->input_method_releases, key);
                serial = wl_display_next_serial (compositor.wl_display);
                mb_text_input_key (seat->lifetime, serial, event->time,
                                   key - XORG_KEYCODE_OFFSET,
                                   WL_KEYBOARD_KEY_STATE_RELEASED);
            }
        }
        return;
    }
    if (!seat->keyboard_focus || pressed == !!BitIsOn (seat->keys, key))
        return;
    serial = wl_display_next_serial (compositor.wl_display);
    if (pressed && mb_text_input_key (seat->lifetime, serial, event->time,
                                      key - XORG_KEYCODE_OFFSET,
                                      WL_KEYBOARD_KEY_STATE_PRESSED))
    {
        SetBit (seat->input_method_keys, key);
        SetBit (seat->input_method_releases, key);
        return;
    }
    if (pressed)
        SetBit (seat->keys, key);
    else
        ClearBit (seat->keys, key);
    wl_list_for_each (input, &seat->resources, link)
    {
        if (input->kind == RESOURCE_KEYBOARD &&
            input->client == seat->keyboard_focus->client &&
            !input->client->failed)
        {
            record_serial (seat, input->client, serial,
                           pressed ? seat->keyboard_focus->window.id : None);
            wl_keyboard_send_key (input->resource, serial, event->time,
                                  key - XORG_KEYCODE_OFFSET,
                                  pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
                                          : WL_KEYBOARD_KEY_STATE_RELEASED);
        }
    }
}

static void
dispatch_xi (struct MbSeat *seat, struct InputEvent *queued)
{
    const xXIGenericDeviceEvent *generic = (const void *)queued->data;
    MbSurface *root;

    if (seat->popup_grab && generic->evtype >= XI_Enter &&
        generic->evtype <= XI_FocusOut)
        return;
    if (generic->evtype >= XI_Enter && generic->evtype <= XI_FocusOut)
    {
        const xXIEnterEvent *event = (const void *)generic;

        if (queued->size < sizeof (*event))
            return;
        root = window_surface (queued->client, event->event);
        if (!root)
            return;
        if (generic->evtype == XI_FocusIn)
        {
            WindowPtr window = mb_window_get (&root->window, DixGetAttrAccess);

            if (!window || !window->realized || !root->content)
                return;
            seat->modifiers = (struct Modifiers){
                event->mods.base_mods, event->mods.latched_mods,
                event->mods.locked_mods, event->group.effective_group
            };
            keyboard_focus (seat, root, queued->keys);
        }
        else if (generic->evtype == XI_FocusOut)
        {
            if (seat->keyboard_focus == root)
                keyboard_focus (seat, NULL, NULL);
        }
        else if (generic->evtype == XI_Leave)
        {
            if (!seat->button_count && seat->pointer_root == root)
            {
                seat->pointer_root = NULL;
                pointer_focus (seat, NULL, 0, 0);
            }
        }
        else
        {
            seat->pointer_root = root;
            seat->root_pointer_x = (double)event->root_x / FIXED_16_ONE;
            seat->root_pointer_y = (double)event->root_y / FIXED_16_ONE;
            pointer_motion (
                seat, root,
                (double)event->event_x / FIXED_16_ONE + root->scene_x,
                (double)event->event_y / FIXED_16_ONE + root->scene_y,
                event->time, FALSE);
        }
        return;
    }
    if (queued->size >= sizeof (xXIDeviceEvent))
    {
        const xXIDeviceEvent *event = (const void *)generic;
        Bool scroll = queued->scroll_delta[WL_POINTER_AXIS_VERTICAL_SCROLL] ||
                      queued->scroll_delta[WL_POINTER_AXIS_HORIZONTAL_SCROLL];

        if (seat->drag_owner && event->evtype >= XI_ButtonPress &&
            event->evtype <= XI_Motion)
        {
            MbDragPosition position;
            unsigned int detail = event->detail;

            if (!queued->redirected_pointer ||
                queued->client != seat->drag_owner)
                return;
            root =
                window_surface (queued->target_client, queued->target_window);
            seat->root_pointer_x = (double)event->root_x / FIXED_16_ONE;
            seat->root_pointer_y = (double)event->root_y / FIXED_16_ONE;
            if (queued->target_screen >= 0 &&
                queued->target_screen < screenInfo.numScreens)
                seat->drag_screen = screenInfo.screens[queued->target_screen];
            position =
                drag_position (root, seat->drag_screen, seat->root_pointer_x,
                               seat->root_pointer_y, event->time);
            position.native = queued->native_window;
            mb_data_drag_motion (seat->lifetime, &position);
            if (!seat->drag_owner || event->evtype == XI_Motion || !detail ||
                detail >= KEYCODE_COUNT ||
                (detail >= X11_SCROLL_UP && detail <= X11_SCROLL_RIGHT))
                return;
            if (event->evtype == XI_ButtonPress &&
                !BitIsOn (seat->buttons, detail))
            {
                SetBit (seat->buttons, detail);
                seat->button_count++;
            }
            else if (event->evtype == XI_ButtonRelease &&
                     BitIsOn (seat->buttons, detail))
            {
                ClearBit (seat->buttons, detail);
                if (seat->button_count)
                    seat->button_count--;
                if (!seat->button_count)
                    mb_data_drag_drop (seat->lifetime);
            }
            return;
        }
        if (seat->popup_grab)
        {
            WindowPtr window;

            if (queued->client != seat->popup_grab->client->lifetime)
                return;
            if (event->evtype == XI_KeyPress || event->evtype == XI_KeyRelease)
            {
                if (event->evtype == XI_KeyPress &&
                    event->detail == KEY_ESC + XORG_KEYCODE_OFFSET)
                    mb_xdg_dismiss_grab (seat->popup_grab);
                else
                    keyboard_key (seat, event);
                return;
            }
            if (!queued->redirected_pointer)
                return;
            root =
                window_surface (queued->target_client, queued->target_window);
            if (root && root->client != seat->popup_grab->client)
                root = NULL;
            if (!root && event->evtype == XI_ButtonPress &&
                (event->detail < X11_SCROLL_UP ||
                 event->detail > X11_SCROLL_RIGHT))
            {
                mb_xdg_dismiss_grab (seat->popup_grab);
                return;
            }
            if (seat->button_count && seat->grab_focus)
                root = mb_subsurface_root (seat->grab_focus);
            window =
                root ? mb_window_get (&root->window, DixGetAttrAccess) : NULL;
            seat->pointer_root = window && window->realized ? root : NULL;
            seat->root_pointer_x = (double)event->root_x / FIXED_16_ONE;
            seat->root_pointer_y = (double)event->root_y / FIXED_16_ONE;
            pointer_motion (
                seat, seat->pointer_root,
                window
                    ? seat->root_pointer_x - window->drawable.x + root->scene_x
                    : 0,
                window
                    ? seat->root_pointer_y - window->drawable.y + root->scene_y
                    : 0,
                event->time, event->evtype == XI_Motion && !scroll);
            if (scroll)
                pointer_scroll (seat, queued->scroll_delta, event->time);
            else if (event->evtype == XI_ButtonPress ||
                     event->evtype == XI_ButtonRelease)
                pointer_button (seat, event->detail,
                                event->evtype == XI_ButtonPress, event->time);
            return;
        }
        root = window_surface (queued->client, event->event);
        if (!root)
            return;
        if (event->evtype == XI_KeyPress || event->evtype == XI_KeyRelease)
        {
            if (seat->keyboard_focus == root)
                keyboard_key (seat, event);
            return;
        }
        seat->pointer_root = root;
        seat->root_pointer_x = (double)event->root_x / FIXED_16_ONE;
        seat->root_pointer_y = (double)event->root_y / FIXED_16_ONE;
        seat->root_x = seat->root_pointer_x;
        seat->root_y = seat->root_pointer_y;
        pointer_motion (seat, root,
                        (double)event->event_x / FIXED_16_ONE + root->scene_x,
                        (double)event->event_y / FIXED_16_ONE + root->scene_y,
                        event->time, event->evtype == XI_Motion && !scroll);
        if (scroll)
            pointer_scroll (seat, queued->scroll_delta, event->time);
        else if (event->evtype == XI_ButtonPress ||
                 event->evtype == XI_ButtonRelease)
            pointer_button (seat, event->detail,
                            event->evtype == XI_ButtonPress, event->time);
    }
}

static void
dispatch_relative_motion (struct MbSeat *seat, struct InputEvent *event)
{
    MbSurface *focus = seat->pointer_focus;
    MbSurface *root;
    struct InputResource *input;
    struct RelativeMotion relative;
    Bool sent = FALSE;

    if (!focus || focus->client->failed || seat->drag_owner ||
        seat->retire_pending)
        return;
    root = mb_subsurface_root (focus);
    if (!root)
        return;
    memcpy (&relative, event->data, sizeof (relative));
    if (relative.grab_client)
    {
        if (relative.grab_client != focus->client->native->index)
            return;
    }
    else if (event->target_client != focus->client->lifetime ||
             event->target_window != root->window.id)
        return;

    wl_list_for_each (input, &seat->resources, link)
    {
        if (input->kind != RESOURCE_RELATIVE_POINTER ||
            input->client != focus->client)
            continue;
        zwp_relative_pointer_v1_send_relative_motion (
            input->resource, (uint32_t)(relative.time >> 32),
            (uint32_t)relative.time, relative.dx, relative.dy,
            relative.dx_unaccel, relative.dy_unaccel);
        sent = TRUE;
    }
    if (!sent)
        return;

    /* Relative motion forms a pointer frame even during an absolute lock. */
    wl_list_for_each (input, &seat->resources, link)
    {
        if (input->kind == RESOURCE_POINTER && input->client == focus->client)
            send_pointer_frame (input);
    }
}

Bool
mb_input_dispatch (void)
{
    struct MbInput *input = compositor.input;
    struct MbSeat *seat;
    unsigned int dispatched = 0;

    if (!input)
        return FALSE;
    reconcile_seats ();
    while (!wl_list_empty (&input->events) &&
           dispatched++ < INPUT_DISPATCH_LIMIT)
    {
        struct InputEvent *event =
            wl_container_of (input->events.next, event, link);
        MbClient *client = mb_client_lookup (event->client);

        seat = NULL;
        wl_list_for_each (seat, &input->seats, link)
        {
            if (seat->lifetime == event->seat)
                break;
        }
        if (&seat->link == &input->seats || seat->removed || !client)
        {
            free_event (event);
            continue;
        }
        switch (event->kind)
        {
        case INPUT_XI:
            dispatch_xi (seat, event);
            break;
        case INPUT_RELATIVE_MOTION:
            dispatch_relative_motion (seat, event);
            break;
        case INPUT_STATE:
            modifiers_changed (seat, event->modifiers);
            break;
        case INPUT_CONTROLS:
            repeat_changed (seat, event->repeat_rate, event->repeat_delay);
            break;
        case INPUT_KEYMAP:
        {
            struct InputResource *resource;
            MbTextKeyboard keyboard;
            uint32_t serial = wl_display_next_serial (compositor.wl_display);

            if (seat->keymap_fd != INVALID_KEYMAP_FD)
                close (seat->keymap_fd);
            seat->keymap_fd = event->keymap_fd;
            event->keymap_fd = INVALID_KEYMAP_FD;
            seat->keymap_size = event->keymap_size;
            seat->modifiers = event->modifiers;
            wl_list_for_each (resource, &seat->resources, link)
            {
                if (resource->kind != RESOURCE_KEYBOARD ||
                    resource->client->failed)
                    continue;
                wl_keyboard_send_keymap (resource->resource,
                                         WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                         seat->keymap_fd, seat->keymap_size);
                if (seat->keyboard_focus &&
                    seat->keyboard_focus->client == resource->client)
                    wl_keyboard_send_modifiers (
                        resource->resource, serial, seat->modifiers.depressed,
                        seat->modifiers.latched, seat->modifiers.locked,
                        seat->modifiers.group);
            }
            repeat_changed (seat, event->repeat_rate, event->repeat_delay);
            if (mb_input_text_keyboard (seat->lifetime, &keyboard))
                mb_text_input_keyboard (seat->lifetime, &keyboard);
            break;
        }
        }
        free_event (event);
    }
    wl_list_for_each (seat, &input->seats, link)
    {
        MbSurface *root = seat->pointer_root;
        WindowPtr window;

        if (seat->removed)
            continue;
        if (seat->drag_owner)
        {
            MbClient *owner = mb_client_lookup (seat->drag_owner);
            DeviceIntPtr pointer;

            if (!owner ||
                dixLookupDevice (&pointer, seat->pointer_id, owner->native,
                                 DixGetAttrAccess) != Success ||
                !pointer->deviceGrab.grab ||
                CLIENT_ID (pointer->deviceGrab.grab->resource) !=
                    owner->native->index)
                mb_data_drag_cancel (seat->lifetime);
            else
            {
                MbDragPosition position;

                root = root_for_window (GetSpriteWindow (pointer));
                seat->drag_screen =
                    pointer->spriteInfo->sprite->hotPhys.pScreen;
                seat->root_pointer_x = pointer->spriteInfo->sprite->hot.x;
                seat->root_pointer_y = pointer->spriteInfo->sprite->hot.y;
                position = drag_position (
                    root, seat->drag_screen, seat->root_pointer_x,
                    seat->root_pointer_y, GetTimeInMillis ());
                WindowPtr native = GetSpriteWindow (pointer);

                position.native = native ? native->drawable.id : None;
                mb_data_drag_motion (seat->lifetime, &position);
            }
            root = NULL;
        }
        if (root)
        {
            window = mb_window_get (&root->window, DixGetAttrAccess);
            pointer_motion (seat, window && window->realized ? root : NULL,
                            window ? seat->root_pointer_x -
                                         window->drawable.x + root->scene_x
                                   : 0,
                            window ? seat->root_pointer_y -
                                         window->drawable.y + root->scene_y
                                   : 0,
                            GetTimeInMillis (), FALSE);
        }
        if (seat->keyboard_focus)
        {
            window = mb_window_get (&seat->keyboard_focus->window,
                                    DixGetAttrAccess);
            if (!window || !window->realized || !seat->keyboard_focus->content)
                keyboard_focus (seat, NULL, NULL);
        }
        update_constraint (seat);
        if (seat->cursor_surface)
        {
            ScreenPtr screen = cursor_screen (seat);
            double x = seat->root_pointer_x - seat->hotspot_x;
            double y = seat->root_pointer_y - seat->hotspot_y;

            if (screen != seat->cursor_output_screen ||
                x != seat->cursor_output_x || y != seat->cursor_output_y)
            {
                seat->cursor_output_screen = screen;
                seat->cursor_output_x = x;
                seat->cursor_output_y = y;
                mb_outputs_invalidate ();
            }
        }
    }
    return !wl_list_empty (&input->events);
}

Bool
mb_input_select_window (MbWindow *window, MbClient *client)
{
    DeviceIntRec all_masters = { .id = XIAllMasterDevices };
    unsigned char mask[XIMaskLen (XI_LASTEVENT)] = { 0 };
    WindowPtr native;

    if (!compositor.input)
        return TRUE;
    native = mb_window_get (window, DixReceiveAccess);
    if (!native)
        return FALSE;
    XISetMask (mask, XI_KeyPress);
    XISetMask (mask, XI_KeyRelease);
    XISetMask (mask, XI_ButtonPress);
    XISetMask (mask, XI_ButtonRelease);
    XISetMask (mask, XI_Motion);
    XISetMask (mask, XI_Enter);
    XISetMask (mask, XI_Leave);
    XISetMask (mask, XI_FocusIn);
    XISetMask (mask, XI_FocusOut);
    return XISetEventMask (&all_masters, native, client->native, sizeof (mask),
                           mask) == Success;
}

void
mb_input_surface_destroyed (MbSurface *surface)
{
    struct MbSeat *seat;
    struct PointerConstraint *constraint, *next;

    wl_list_for_each_safe (constraint, next, &surface->constraints,
                           surface_link)
    {
        constraint_deactivate (constraint, TRUE);
        constraint_detach (constraint);
    }
    if (!compositor.input)
        return;
    wl_list_for_each (seat, &compositor.input->seats, link)
    {
        if (seat->cursor_surface == surface)
            clear_cursor (seat);
        if (seat->pointer_root == surface || seat->pointer_focus == surface ||
            seat->grab_focus == surface)
        {
            pointer_focus (seat, NULL, 0, 0);
            seat->grab_focus = NULL;
            if (seat->pointer_root == surface)
                seat->pointer_root = NULL;
            seat->button_count = 0;
            memset (seat->buttons, 0, sizeof (seat->buttons));
        }
        if (seat->keyboard_focus == surface)
            keyboard_focus (seat, NULL, NULL);
    }
}

Bool
mb_input_initialize (void)
{
    struct MbInput *input;
    ExtensionEntry *extension = CheckExtension ("XInputExtension");
    DeviceIntRec all_devices = { .id = XIAllDevices };
    unsigned char mask[XIMaskLen (XI_LASTEVENT)] = { 0 };
    int screen;

    if (!extension || !RT_XKBCLIENT)
        return FALSE;
    input = calloc (1, sizeof (*input));
    if (!input)
        return FALSE;
    wl_list_init (&input->seats);
    wl_list_init (&input->events);
    input->xi_opcode = extension->base;
    input->touchpad_type = MakeAtom (XI_TOUCHPAD, strlen (XI_TOUCHPAD), TRUE);
    compositor.input = input;
    input->constraints_global = wl_global_create (
        compositor.wl_display, &zwp_pointer_constraints_v1_interface,
        CONSTRAINTS_VERSION, NULL, bind_constraints);
    if (!input->constraints_global)
        goto fail;
    input->relative_pointer_global = wl_global_create (
        compositor.wl_display, &zwp_relative_pointer_manager_v1_interface,
        RELATIVE_POINTER_VERSION, NULL, bind_relative_pointer_manager);
    if (!input->relative_pointer_global)
        goto fail;
    compositor.bridge_client->native->xkbClientFlags |= _XkbClientInitialized;
    compositor.bridge_client->native->mapNotifyMask = XkbAllMapComponentsMask;
    compositor.bridge_client->native->newKeyboardNotifyMask =
        XkbAllNewKeyboardEventsMask;
    if (!AddCallback (&EventCallback, native_event, NULL))
        goto fail;
    input->callback_registered = TRUE;
    if (!AddCallback (&RelativeMotionCallback, native_relative_motion, NULL))
        goto fail;
    input->relative_motion_registered = TRUE;
    XISetMask (mask, XI_HierarchyChanged);
    XISetMask (mask, XI_DeviceChanged);
    for (screen = 0; screen < screenInfo.numScreens; screen++)
    {
        WindowPtr root;
        DeviceIntRec all_masters = { .id = XIAllMasterDevices };
        unsigned char raw[XIMaskLen (XI_RawMotion)] = { 0 };

        if (dixLookupWindow (&root,
                             screenInfo.screens[screen]->root->drawable.id,
                             compositor.bridge_client->native,
                             DixReceiveAccess) != Success ||
            XISetEventMask (&all_devices, root,
                            compositor.bridge_client->native, sizeof (mask),
                            mask) != Success)
            goto fail;
        /* XI2 delivers raw motion on every root. Select it on just one. */
        XISetMask (raw, XI_RawMotion);
        if (screen == 0 && XISetEventMask (&all_masters, root,
                                           compositor.bridge_client->native,
                                           sizeof (raw), raw) != Success)
            goto fail;
    }
    reconcile_seats ();
    if (compositor.bridge_client->failed)
        goto fail;
    return TRUE;

fail:
    mb_input_shutdown ();
    return FALSE;
}

void
mb_input_shutdown (void)
{
    struct MbInput *input = compositor.input;
    struct MbSeat *seat, *next_seat;
    struct InputEvent *event, *next_event;

    if (!input)
        return;
    if (input->callback_registered)
        DeleteCallback (&EventCallback, native_event, NULL);
    if (input->relative_motion_registered)
        DeleteCallback (&RelativeMotionCallback, native_relative_motion, NULL);
    wl_list_for_each_safe (event, next_event, &input->events, link)
    {
        free_event (event);
    }
    if (input->constraints_global)
        wl_global_destroy (input->constraints_global);
    if (input->relative_pointer_global)
        wl_global_destroy (input->relative_pointer_global);
    compositor.input = NULL;
    wl_list_for_each_safe (seat, next_seat, &input->seats, link)
    {
        struct InputResource *resource, *next_resource;
        struct PointerConstraint *constraint, *next_constraint;

        wl_list_for_each_safe (constraint, next_constraint, &seat->constraints,
                               seat_link)
        {
            constraint_deactivate (constraint, FALSE);
            constraint_detach (constraint);
        }
        clear_cursor (seat);
        wl_global_destroy (seat->global);
        wl_list_for_each_safe (resource, next_resource, &seat->resources, link)
        {
            wl_resource_destroy (resource->resource);
        }
        if (seat->keyboard_subscription && compositor.bridge_client->native)
            FreeResource (seat->keyboard_subscription, RT_NONE);
        if (seat->keymap_fd != INVALID_KEYMAP_FD)
            close (seat->keymap_fd);
        wl_list_remove (&seat->link);
        free (seat);
    }
    free (input);
}
