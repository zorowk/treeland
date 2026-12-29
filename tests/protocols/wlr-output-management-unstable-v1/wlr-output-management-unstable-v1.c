// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "client-connection.h"
#include "server-bridge-api.h"
#include "wlr-output-management-unstable-v1-client-protocol.h"
#include "wlr-output-management-unstable-v1.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

extern void output_management_read_server_state(void *data);
extern void output_management_render(void *data);
extern void output_management_add_transaction_outputs(void *data);
extern void output_management_render_named(void *data);
extern void output_management_render_all(void *data);
extern void output_management_unplug_named(void *data);
extern void output_management_recreate_named(void *data);
extern void output_management_disable_named(void *data);
extern void output_management_switch_session(void *data);
extern void output_management_restore_session(void *data);
extern void output_management_read_transaction_state(void *data);

struct output_events {
    struct zwlr_output_head_v1 *head;
    struct zwlr_output_mode_v1 *mode;
    uint32_t serial;
    int manager_done_count;
    int manager_finished_count;
    int head_name_count;
    int head_description_count;
    int head_enabled_count;
    int head_current_mode_count;
    int head_position_count;
    int head_transform_count;
    int head_scale_count;
    int head_adaptive_sync_count;
    int mode_size_count;
    int mode_refresh_count;
    int mode_preferred_count;
    int configuration_succeeded_count;
    int configuration_failed_count;
    int configuration_cancelled_count;
    int position_x;
    int position_y;
};

static const struct zwlr_output_mode_v1_listener mode_listener;

static void head_name(void *data, struct zwlr_output_head_v1 *head, const char *name)
{
    (void)head;
    (void)name;
    ((struct output_events *)data)->head_name_count++;
}

static void head_description(void *data, struct zwlr_output_head_v1 *head, const char *description)
{
    (void)head;
    (void)description;
    ((struct output_events *)data)->head_description_count++;
}

static void head_physical_size(void *data, struct zwlr_output_head_v1 *head, int32_t width, int32_t height)
{
    (void)data;
    (void)head;
    (void)width;
    (void)height;
}

static void head_mode(void *data, struct zwlr_output_head_v1 *head, struct zwlr_output_mode_v1 *mode)
{
    (void)head;
    struct output_events *events = data;
    events->mode = mode;
    zwlr_output_mode_v1_add_listener(mode, &mode_listener, events);
}

static void head_enabled(void *data, struct zwlr_output_head_v1 *head, int32_t enabled)
{
    (void)head;
    (void)enabled;
    ((struct output_events *)data)->head_enabled_count++;
}

static void head_current_mode(void *data, struct zwlr_output_head_v1 *head, struct zwlr_output_mode_v1 *mode)
{
    (void)head;
    (void)mode;
    ((struct output_events *)data)->head_current_mode_count++;
}

static void head_position(void *data, struct zwlr_output_head_v1 *head, int32_t x, int32_t y)
{
    (void)head;
    struct output_events *events = data;
    events->position_x = x;
    events->position_y = y;
    events->head_position_count++;
}

static void head_transform(void *data, struct zwlr_output_head_v1 *head, int32_t transform)
{
    (void)head;
    (void)transform;
    ((struct output_events *)data)->head_transform_count++;
}

static void head_scale(void *data, struct zwlr_output_head_v1 *head, wl_fixed_t scale)
{
    (void)head;
    (void)scale;
    ((struct output_events *)data)->head_scale_count++;
}

static void head_finished(void *data, struct zwlr_output_head_v1 *head)
{
    (void)data;
    (void)head;
}

static void head_make(void *data, struct zwlr_output_head_v1 *head, const char *make)
{
    (void)data;
    (void)head;
    (void)make;
}

static void head_model(void *data, struct zwlr_output_head_v1 *head, const char *model)
{
    (void)data;
    (void)head;
    (void)model;
}

static void head_serial_number(void *data, struct zwlr_output_head_v1 *head, const char *serial_number)
{
    (void)data;
    (void)head;
    (void)serial_number;
}

static void head_adaptive_sync(void *data, struct zwlr_output_head_v1 *head, uint32_t state)
{
    (void)head;
    (void)state;
    ((struct output_events *)data)->head_adaptive_sync_count++;
}

static const struct zwlr_output_head_v1_listener head_listener = {
    .name = head_name,
    .description = head_description,
    .physical_size = head_physical_size,
    .mode = head_mode,
    .enabled = head_enabled,
    .current_mode = head_current_mode,
    .position = head_position,
    .transform = head_transform,
    .scale = head_scale,
    .finished = head_finished,
    .make = head_make,
    .model = head_model,
    .serial_number = head_serial_number,
    .adaptive_sync = head_adaptive_sync,
};

static void mode_size(void *data, struct zwlr_output_mode_v1 *mode, int32_t width, int32_t height)
{
    (void)mode;
    (void)width;
    (void)height;
    ((struct output_events *)data)->mode_size_count++;
}

static void mode_refresh(void *data, struct zwlr_output_mode_v1 *mode, int32_t refresh)
{
    (void)mode;
    (void)refresh;
    ((struct output_events *)data)->mode_refresh_count++;
}

static void mode_preferred(void *data, struct zwlr_output_mode_v1 *mode)
{
    (void)mode;
    ((struct output_events *)data)->mode_preferred_count++;
}

static void mode_finished(void *data, struct zwlr_output_mode_v1 *mode)
{
    (void)data;
    (void)mode;
}

static const struct zwlr_output_mode_v1_listener mode_listener = {
    .size = mode_size,
    .refresh = mode_refresh,
    .preferred = mode_preferred,
    .finished = mode_finished,
};

static void manager_head(void *data, struct zwlr_output_manager_v1 *manager,
                         struct zwlr_output_head_v1 *head)
{
    (void)manager;
    struct output_events *events = data;
    events->head = head;
    zwlr_output_head_v1_add_listener(head, &head_listener, events);
}

static void manager_done(void *data, struct zwlr_output_manager_v1 *manager, uint32_t serial)
{
    (void)manager;
    struct output_events *events = data;
    events->serial = serial;
    events->manager_done_count++;
}

static void manager_finished(void *data, struct zwlr_output_manager_v1 *manager)
{
    (void)manager;
    ((struct output_events *)data)->manager_finished_count++;
}

static const struct zwlr_output_manager_v1_listener manager_listener = {
    .head = manager_head,
    .done = manager_done,
    .finished = manager_finished,
};

static void configuration_succeeded(void *data, struct zwlr_output_configuration_v1 *configuration)
{
    (void)configuration;
    ((struct output_events *)data)->configuration_succeeded_count++;
}

static void configuration_failed(void *data, struct zwlr_output_configuration_v1 *configuration)
{
    (void)configuration;
    ((struct output_events *)data)->configuration_failed_count++;
}

static void configuration_cancelled(void *data, struct zwlr_output_configuration_v1 *configuration)
{
    (void)configuration;
    ((struct output_events *)data)->configuration_cancelled_count++;
}

static const struct zwlr_output_configuration_v1_listener configuration_listener = {
    .succeeded = configuration_succeeded,
    .failed = configuration_failed,
    .cancelled = configuration_cancelled,
};

static int read_server_state(struct output_management_server_state *state)
{
    memset(state, 0, sizeof(*state));
    return invoke_on_server_thread(output_management_read_server_state, state);
}

/* ---- output configuration transaction scenarios ---- */

#define TXN_MAX_HEADS OUTPUT_MANAGEMENT_TRANSACTION_MAX_HEADS

struct txn_events;

struct txn_head {
    struct txn_events *events;
    struct zwlr_output_head_v1 *head;
    char name[64];
    int finished;
    int scale_changes;
    wl_fixed_t scale;
};

struct txn_events {
    struct wl_display *display;
    struct zwlr_output_manager_v1 *manager;
    struct txn_head heads[TXN_MAX_HEADS];
    int head_count;
    uint32_t serial;
    int done_count;
    int finished_count;
    int succeeded_count;
    int failed_count;
    int cancelled_count;
};

static void txn_head_description(void *data, struct zwlr_output_head_v1 *head, const char *description)
{
    (void)data;
    (void)head;
    (void)description;
}

static void txn_head_physical_size(void *data, struct zwlr_output_head_v1 *head,
                                   int32_t width, int32_t height)
{
    (void)data;
    (void)head;
    (void)width;
    (void)height;
}

static void txn_mode_size(void *data, struct zwlr_output_mode_v1 *mode,
                          int32_t width, int32_t height)
{
    (void)data;
    (void)mode;
    (void)width;
    (void)height;
}

static void txn_mode_refresh(void *data, struct zwlr_output_mode_v1 *mode, int32_t refresh)
{
    (void)data;
    (void)mode;
    (void)refresh;
}

static void txn_mode_preferred(void *data, struct zwlr_output_mode_v1 *mode)
{
    (void)data;
    (void)mode;
}

static void txn_mode_finished(void *data, struct zwlr_output_mode_v1 *mode)
{
    (void)data;
    (void)mode;
}

static const struct zwlr_output_mode_v1_listener txn_mode_listener = {
    .size = txn_mode_size,
    .refresh = txn_mode_refresh,
    .preferred = txn_mode_preferred,
    .finished = txn_mode_finished,
};

static void txn_head_mode(void *data, struct zwlr_output_head_v1 *head,
                          struct zwlr_output_mode_v1 *mode)
{
    (void)head;
    zwlr_output_mode_v1_add_listener(mode, &txn_mode_listener, data);
}

static void txn_head_enabled(void *data, struct zwlr_output_head_v1 *head, int32_t enabled)
{
    (void)data;
    (void)head;
    (void)enabled;
}

static void txn_head_current_mode(void *data, struct zwlr_output_head_v1 *head,
                                  struct zwlr_output_mode_v1 *mode)
{
    (void)data;
    (void)head;
    (void)mode;
}

static void txn_head_position(void *data, struct zwlr_output_head_v1 *head,
                              int32_t x, int32_t y)
{
    (void)data;
    (void)head;
    (void)x;
    (void)y;
}

static void txn_head_transform(void *data, struct zwlr_output_head_v1 *head, int32_t transform)
{
    (void)data;
    (void)head;
    (void)transform;
}

static void txn_head_scale(void *data, struct zwlr_output_head_v1 *head, wl_fixed_t scale)
{
    (void)head;
    struct txn_head *tracked = data;
    if (tracked->scale != scale)
        tracked->scale_changes++;
    tracked->scale = scale;
}

static void txn_head_finished(void *data, struct zwlr_output_head_v1 *head)
{
    (void)head;
    struct txn_head *tracked = data;
    if (tracked)
        tracked->finished = 1;
}

static void txn_head_make(void *data, struct zwlr_output_head_v1 *head, const char *make)
{
    (void)data;
    (void)head;
    (void)make;
}

static void txn_head_model(void *data, struct zwlr_output_head_v1 *head, const char *model)
{
    (void)data;
    (void)head;
    (void)model;
}

static void txn_head_serial_number(void *data, struct zwlr_output_head_v1 *head,
                                   const char *serial_number)
{
    (void)data;
    (void)head;
    (void)serial_number;
}

static void txn_head_adaptive_sync(void *data, struct zwlr_output_head_v1 *head, uint32_t state)
{
    (void)data;
    (void)head;
    (void)state;
}

static void txn_head_name(void *data, struct zwlr_output_head_v1 *head, const char *name)
{
    (void)head;
    struct txn_head *tracked = data;
    if (tracked)
        snprintf(tracked->name, sizeof(tracked->name), "%s", name ? name : "");
}

static const struct zwlr_output_head_v1_listener txn_head_listener = {
    .name = txn_head_name,
    .description = txn_head_description,
    .physical_size = txn_head_physical_size,
    .mode = txn_head_mode,
    .enabled = txn_head_enabled,
    .current_mode = txn_head_current_mode,
    .position = txn_head_position,
    .transform = txn_head_transform,
    .scale = txn_head_scale,
    .finished = txn_head_finished,
    .make = txn_head_make,
    .model = txn_head_model,
    .serial_number = txn_head_serial_number,
    .adaptive_sync = txn_head_adaptive_sync,
};

static void txn_manager_head(void *data, struct zwlr_output_manager_v1 *manager,
                             struct zwlr_output_head_v1 *head)
{
    (void)manager;
    struct txn_events *events = data;
    if (!events || events->head_count >= TXN_MAX_HEADS)
        return;
    struct txn_head *tracked = &events->heads[events->head_count++];
    memset(tracked, 0, sizeof(*tracked));
    tracked->events = events;
    tracked->head = head;
    zwlr_output_head_v1_add_listener(head, &txn_head_listener, tracked);
}

static void txn_manager_done(void *data, struct zwlr_output_manager_v1 *manager, uint32_t serial)
{
    (void)manager;
    struct txn_events *events = data;
    if (!events)
        return;
    events->serial = serial;
    events->done_count++;
}

static void txn_manager_finished(void *data, struct zwlr_output_manager_v1 *manager)
{
    (void)manager;
    struct txn_events *events = data;
    if (events)
        events->finished_count++;
}

static const struct zwlr_output_manager_v1_listener txn_manager_listener = {
    .head = txn_manager_head,
    .done = txn_manager_done,
    .finished = txn_manager_finished,
};

static void txn_configuration_succeeded(void *data,
                                        struct zwlr_output_configuration_v1 *configuration)
{
    (void)configuration;
    ((struct txn_events *)data)->succeeded_count++;
}

static void txn_configuration_failed(void *data,
                                     struct zwlr_output_configuration_v1 *configuration)
{
    (void)configuration;
    ((struct txn_events *)data)->failed_count++;
}

static void txn_configuration_cancelled(void *data,
                                        struct zwlr_output_configuration_v1 *configuration)
{
    (void)configuration;
    ((struct txn_events *)data)->cancelled_count++;
}

static const struct zwlr_output_configuration_v1_listener txn_configuration_listener = {
    .succeeded = txn_configuration_succeeded,
    .failed = txn_configuration_failed,
    .cancelled = txn_configuration_cancelled,
};

static void txn_reset_results(struct txn_events *events)
{
    events->succeeded_count = 0;
    events->failed_count = 0;
    events->cancelled_count = 0;
}

static struct zwlr_output_configuration_v1 *txn_create_configuration(struct txn_events *events)
{
    if (wl_display_roundtrip(events->display) < 0)
        return NULL;
    struct zwlr_output_configuration_v1 *configuration =
        zwlr_output_manager_v1_create_configuration(events->manager, events->serial);
    if (!configuration)
        return NULL;
    zwlr_output_configuration_v1_add_listener(configuration,
                                             &txn_configuration_listener, events);
    return configuration;
}

static int txn_enable_head(struct zwlr_output_configuration_v1 *configuration,
                           struct txn_head *head,
                           int32_t x, int32_t y, int scale_milli, int32_t transform)
{
    struct zwlr_output_configuration_head_v1 *configHead =
        zwlr_output_configuration_v1_enable_head(configuration, head->head);
    if (!configHead)
        return 0;
    zwlr_output_configuration_head_v1_set_custom_mode(configHead, 1920, 1080, 0);
    zwlr_output_configuration_head_v1_set_position(configHead, x, y);
    zwlr_output_configuration_head_v1_set_transform(configHead, transform);
    zwlr_output_configuration_head_v1_set_scale(
        configHead, wl_fixed_from_double(scale_milli / 1000.0));
    zwlr_output_configuration_head_v1_set_adaptive_sync(
        configHead, ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_DISABLED);
    return 1;
}

static int txn_read_state(struct output_management_transaction_state *state)
{
    memset(state, 0, sizeof(*state));
    return invoke_on_server_thread(output_management_read_transaction_state, state);
}

static int txn_state_find(const struct output_management_transaction_state *state,
                          const char *name)
{
    for (int i = 0; i < state->head_count && i < TXN_MAX_HEADS; ++i) {
        if (strcmp(state->heads[i].name, name) == 0)
            return i;
    }
    return -1;
}

static int txn_head_equal(const struct output_management_transaction_head *left,
                          const struct output_management_transaction_head *right)
{
    return strcmp(left->name, right->name) == 0
        && left->enabled == right->enabled
        && left->active == right->active
        && left->layout_member == right->layout_member
        && left->transform == right->transform
        && left->scale_milli == right->scale_milli
        && left->desktop_x == right->desktop_x
        && left->desktop_y == right->desktop_y
        && left->desktop_width == right->desktop_width
        && left->desktop_height == right->desktop_height
        && left->pending_state == right->pending_state
        && left->pending_scale_milli == right->pending_scale_milli;
}

static int txn_state_equal(const struct output_management_transaction_state *expected,
                           const struct output_management_transaction_state *actual)
{
    if (expected->output_count != actual->output_count
        || expected->head_count != actual->head_count
        || expected->layout_count != actual->layout_count
        || expected->active_layout_count != actual->active_layout_count
        || expected->primary_exists != actual->primary_exists
        || expected->primary_enabled != actual->primary_enabled
        || strcmp(expected->primary_name, actual->primary_name) != 0)
        return 0;
    for (int i = 0; i < expected->head_count && i < TXN_MAX_HEADS; ++i) {
        const int actualIndex = txn_state_find(actual, expected->heads[i].name);
        if (actualIndex < 0
            || !txn_head_equal(&expected->heads[i], &actual->heads[actualIndex]))
            return 0;
    }
    return 1;
}

static int txn_other_scale(int current)
{
    static const int scales[] = { 1000, 1250, 1500, 1750, 2000 };
    for (size_t i = 0; i < sizeof(scales) / sizeof(scales[0]); ++i) {
        if (scales[i] != current)
            return scales[i];
    }
    return 1000;
}

static int txn_named_action(server_thread_callback callback, const char *name)
{
    struct output_management_named_request request;
    memset(&request, 0, sizeof(request));
    snprintf(request.name, sizeof(request.name), "%s", name);
    if (!invoke_on_server_thread(callback, &request))
        return 0;
    return request.result;
}

static int run_transaction_scenarios(const char *socket_name)
{
    struct client_connection connection;
    struct zwlr_output_manager_v1 *manager = NULL;
    struct txn_events events;
    struct output_management_transaction_state before;
    struct output_management_transaction_state after;
    struct zwlr_output_configuration_v1 *configuration = NULL;
    struct txn_head *headA = NULL;
    struct txn_head *headB = NULL;
    struct txn_head *headC = NULL;
    int stage = 0;
    int result = 1;
    int adds = 0;

    memset(&connection, 0, sizeof(connection));
    memset(&events, 0, sizeof(events));
    memset(&before, 0, sizeof(before));
    memset(&after, 0, sizeof(after));

    stage = 1;
    if (!invoke_on_server_thread(output_management_add_transaction_outputs, &adds) || !adds)
        goto done;
    if (!invoke_on_server_thread(output_management_render_all, &adds) || adds < 3)
        goto done;

    if (!client_connect(&connection, socket_name))
        goto done;
    manager = client_bind(&connection, "zwlr_output_manager_v1",
                          &zwlr_output_manager_v1_interface, 4);
    if (!manager)
        goto done;
    events.manager = manager;
    events.display = connection.display;
    zwlr_output_manager_v1_add_listener(manager, &txn_manager_listener, &events);
    if (wl_display_roundtrip(connection.display) < 0
        || events.head_count < 3 || !events.done_count || !events.serial)
        goto done;

    stage = 2;
    if (!txn_read_state(&before) || before.head_count < 3)
        goto done;
    const char *primaryName = before.primary_name;
    for (int i = 0; i < events.head_count; ++i) {
        if (primaryName[0] && strcmp(events.heads[i].name, primaryName) == 0) {
            headA = &events.heads[i];
        } else if (!headB) {
            headB = &events.heads[i];
        } else if (!headC) {
            headC = &events.heads[i];
        }
    }
    if (!headA) {
        for (int i = 0; i < events.head_count; ++i) {
            if (&events.heads[i] != headB && &events.heads[i] != headC) {
                headA = &events.heads[i];
                break;
            }
        }
    }
    if (!headA || !headB || !headC
        || txn_state_find(&before, headA->name) < 0
        || txn_state_find(&before, headB->name) < 0
        || txn_state_find(&before, headC->name) < 0)
        goto done;

    // 1. Only test must not publish layout, persist configuration or stage a
    //    helper state.
    stage = 3;
    txn_reset_results(&events);
    configuration = txn_create_configuration(&events);
    if (!configuration)
        goto done;
    {
        const int idx = txn_state_find(&before, headA->name);
        if (!txn_enable_head(configuration, headA,
                             before.heads[idx].desktop_x,
                             before.heads[idx].desktop_y,
                             txn_other_scale(before.heads[idx].scale_milli),
                             before.heads[idx].transform))
            goto done;
    }
    zwlr_output_configuration_v1_test(configuration);
    if (wl_display_roundtrip(connection.display) < 0
        || events.succeeded_count != 1 || events.failed_count || events.cancelled_count)
        goto done;
    zwlr_output_configuration_v1_destroy(configuration);
    configuration = NULL;
    if (wl_display_roundtrip(connection.display) < 0
        || !txn_read_state(&after) || !txn_state_equal(&before, &after))
        goto done;

    // 2. Repeating disable must not wait for a frame from B. In a mixed
    //    transaction only A needs a frame, and B must not finish it early.
    stage = 4;
    if (!txn_named_action(output_management_disable_named, headB->name))
        goto done;
    for (int mixed = 0; mixed < 2; ++mixed) {
        txn_reset_results(&events);
        configuration = txn_create_configuration(&events);
        if (!configuration)
            goto done;
        zwlr_output_configuration_v1_disable_head(configuration, headB->head);
        if (mixed) {
            const int idx = txn_state_find(&after, headA->name);
            if (idx < 0 || !txn_enable_head(configuration, headA,
                                            after.heads[idx].desktop_x,
                                            after.heads[idx].desktop_y,
                                            after.heads[idx].scale_milli,
                                            after.heads[idx].transform))
                goto done;
        }
        zwlr_output_configuration_v1_apply(configuration);
        if (mixed && (wl_display_roundtrip(connection.display) < 0
                      || events.succeeded_count || events.failed_count || events.cancelled_count
                      || !txn_named_action(output_management_render_named, headA->name)))
            goto done;
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count != 1 || events.failed_count || events.cancelled_count
            || !txn_read_state(&after))
            goto done;
        const int idx = txn_state_find(&after, headB->name);
        if (idx < 0 || after.heads[idx].enabled || after.heads[idx].active
            || after.heads[idx].layout_member || after.heads[idx].pending_state)
            goto done;
        zwlr_output_configuration_v1_destroy(configuration);
        configuration = NULL;
    }

    // A subsequent enable must still finish without a fixture render.
    txn_reset_results(&events);
    configuration = txn_create_configuration(&events);
    if (!configuration)
        goto done;
    {
        const int idx = txn_state_find(&before, headB->name);
        if (!txn_enable_head(configuration, headB,
                             before.heads[idx].desktop_x,
                             before.heads[idx].desktop_y,
                             before.heads[idx].scale_milli,
                             before.heads[idx].transform))
            goto done;
    }
    zwlr_output_configuration_v1_apply(configuration);
    if (wl_display_roundtrip(connection.display) < 0
        || events.succeeded_count != 1 || events.failed_count || events.cancelled_count)
        goto done;
    zwlr_output_configuration_v1_destroy(configuration);
    configuration = NULL;
    if (wl_display_roundtrip(connection.display) < 0
        || !txn_read_state(&after) || !txn_state_equal(&before, &after))
        goto done;

    // 3. Complete multi-head apply: render all three heads once.
    stage = 5;
    txn_reset_results(&events);
    configuration = txn_create_configuration(&events);
    if (!configuration)
        goto done;
    {
        struct txn_head *heads[3] = { headA, headB, headC };
        int scales[3];
        for (int i = 0; i < 3; ++i) {
            const int idx = txn_state_find(&before, heads[i]->name);
            scales[i] = txn_other_scale(before.heads[idx].scale_milli);
            if (!txn_enable_head(configuration, heads[i],
                                 before.heads[idx].desktop_x,
                                 before.heads[idx].desktop_y,
                                 scales[i], before.heads[idx].transform))
                goto done;
        }
        zwlr_output_configuration_v1_apply(configuration);
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count || events.failed_count || events.cancelled_count)
            goto done;
        int rendered = 0;
        if (!invoke_on_server_thread(output_management_render_all, &rendered) || rendered < 3)
            goto done;
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count != 1 || events.failed_count || events.cancelled_count)
            goto done;
        zwlr_output_configuration_v1_destroy(configuration);
        configuration = NULL;
        if (wl_display_roundtrip(connection.display) < 0
            || !txn_read_state(&after)
            || after.output_count != 3 || after.head_count != 3
            || after.layout_count != 3 || after.active_layout_count != 3
            || !after.primary_exists || !after.primary_enabled)
            goto done;
        for (int i = 0; i < 3; ++i) {
            const int idxBefore = txn_state_find(&before, heads[i]->name);
            const int idxAfter = txn_state_find(&after, heads[i]->name);
            if (idxAfter < 0 || !after.heads[idxAfter].enabled
                || !after.heads[idxAfter].active || !after.heads[idxAfter].layout_member
                || after.heads[idxAfter].scale_milli != scales[i]
                || after.heads[idxAfter].transform != before.heads[idxBefore].transform
                || after.heads[idxAfter].pending_state)
                goto done;
        }
    }
    before = after;

    // 4. Partial apply updates only the specified head.
    stage = 6;
    {
        struct output_management_transaction_state partialBefore = before;
        txn_reset_results(&events);
        configuration = txn_create_configuration(&events);
        if (!configuration)
            goto done;
        const int idxA = txn_state_find(&partialBefore, headA->name);
        const int scaleA = txn_other_scale(partialBefore.heads[idxA].scale_milli);
        if (!txn_enable_head(configuration, headA,
                             partialBefore.heads[idxA].desktop_x,
                             partialBefore.heads[idxA].desktop_y,
                             scaleA, partialBefore.heads[idxA].transform))
            goto done;
        zwlr_output_configuration_v1_apply(configuration);
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count || events.failed_count || events.cancelled_count)
            goto done;
        if (!txn_named_action(output_management_render_named, headA->name))
            goto done;
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count != 1 || events.failed_count || events.cancelled_count)
            goto done;
        zwlr_output_configuration_v1_destroy(configuration);
        configuration = NULL;
        if (wl_display_roundtrip(connection.display) < 0
            || !txn_read_state(&after))
            goto done;
        const int afterA = txn_state_find(&after, headA->name);
        if (afterA < 0 || after.heads[afterA].scale_milli != scaleA
            || !after.heads[afterA].enabled || !after.heads[afterA].active
            || !after.heads[afterA].layout_member || after.heads[afterA].pending_state)
            goto done;
        const char *unchanged[2] = { headB->name, headC->name };
        for (int i = 0; i < 2; ++i) {
            const int beforeIdx = txn_state_find(&partialBefore, unchanged[i]);
            const int afterIdx = txn_state_find(&after, unchanged[i]);
            if (afterIdx < 0
                || !txn_head_equal(&partialBefore.heads[beforeIdx], &after.heads[afterIdx]))
                goto done;
        }
        before = after;
    }

    // 5. Session switch cancels an in-flight apply after one head committed:
    //    the committed head is restored, the client gets one failed result and
    //    the next request completes even though the old helper jobs remain.
    stage = 7;
    {
        int scales[3];
        struct txn_head *heads[3] = { headA, headB, headC };
        txn_reset_results(&events);
        configuration = txn_create_configuration(&events);
        if (!configuration)
            goto done;
        for (int i = 0; i < 3; ++i) {
            const int idx = txn_state_find(&before, heads[i]->name);
            scales[i] = txn_other_scale(before.heads[idx].scale_milli);
            if (!txn_enable_head(configuration, heads[i],
                                 before.heads[idx].desktop_x,
                                 before.heads[idx].desktop_y,
                                 scales[i], before.heads[idx].transform))
                goto done;
        }
        zwlr_output_configuration_v1_apply(configuration);
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count || events.failed_count || events.cancelled_count)
            goto done;
        if (!txn_named_action(output_management_render_named, headA->name))
            goto done;
        int switched = 0;
        if (!invoke_on_server_thread(output_management_switch_session, &switched) || !switched)
            goto done;
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count || events.failed_count != 1
            || events.cancelled_count)
            goto done;
        zwlr_output_configuration_v1_destroy(configuration);
        configuration = NULL;
        if (wl_display_roundtrip(connection.display) < 0
            || !txn_read_state(&after) || !txn_state_equal(&before, &after))
            goto done;
        int restored = 0;
        if (!invoke_on_server_thread(output_management_restore_session, &restored) || !restored)
            goto done;
        if (wl_display_roundtrip(connection.display) < 0
            || wl_display_roundtrip(connection.display) < 0)
            goto done;

        txn_reset_results(&events);
        configuration = txn_create_configuration(&events);
        if (!configuration)
            goto done;
        const int idxB = txn_state_find(&before, headB->name);
        const int idxC = txn_state_find(&before, headC->name);
        const int nextB = txn_other_scale(before.heads[idxB].scale_milli);
        const int nextC = txn_other_scale(before.heads[idxC].scale_milli);
        if (!txn_enable_head(configuration, headB,
                             before.heads[idxB].desktop_x,
                             before.heads[idxB].desktop_y,
                             nextB, before.heads[idxB].transform)
            || !txn_enable_head(configuration, headC,
                                before.heads[idxC].desktop_x,
                                before.heads[idxC].desktop_y,
                                nextC, before.heads[idxC].transform))
            goto done;
        zwlr_output_configuration_v1_apply(configuration);
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count || events.failed_count || events.cancelled_count)
            goto done;
        int rendered = 0;
        if (!invoke_on_server_thread(output_management_render_all, &rendered) || rendered < 3)
            goto done;
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count != 1 || events.failed_count || events.cancelled_count)
            goto done;
        zwlr_output_configuration_v1_destroy(configuration);
        configuration = NULL;
        if (wl_display_roundtrip(connection.display) < 0
            || !txn_read_state(&after))
            goto done;
        const int afterB = txn_state_find(&after, headB->name);
        const int afterC = txn_state_find(&after, headC->name);
        if (afterB < 0 || afterC < 0
            || after.heads[afterB].scale_milli != nextB
            || after.heads[afterC].scale_milli != nextC
            || after.heads[afterB].pending_state || after.heads[afterC].pending_state)
            goto done;
        before = after;
    }

    // 6. A succeeds, B's helper disappears before its commit, and C is
    //    unplugged. The failed batch restores A, publishes the two surviving
    //    desktops, and a follow-up configuration completes.
    stage = 8;
    {
        struct txn_head *heads[3] = { headA, headB, headC };
        int scales[3];
        txn_reset_results(&events);
        configuration = txn_create_configuration(&events);
        if (!configuration)
            goto done;
        for (int i = 0; i < 3; ++i) {
            const int idx = txn_state_find(&before, heads[i]->name);
            scales[i] = txn_other_scale(before.heads[idx].scale_milli);
            if (!txn_enable_head(configuration, heads[i],
                                 before.heads[idx].desktop_x,
                                 before.heads[idx].desktop_y,
                                 scales[i], before.heads[idx].transform))
                goto done;
        }
        zwlr_output_configuration_v1_apply(configuration);
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count || events.failed_count || events.cancelled_count)
            goto done;
        const int scale_changes = headA->scale_changes;
        if (!txn_named_action(output_management_render_named, headA->name))
            goto done;
        struct output_management_transaction_state staged;
        if (!txn_read_state(&staged))
            goto done;
        const int stagedA = txn_state_find(&staged, headA->name);
        const int stagedB = txn_state_find(&staged, headB->name);
        if (stagedA < 0 || stagedB < 0 || staged.heads[stagedA].scale_milli != scales[0]
            || staged.heads[stagedA].pending_state || !staged.heads[stagedB].pending_state
            || staged.heads[stagedB].pending_scale_milli != scales[1])
            goto done;
        if (!txn_named_action(output_management_unplug_named, headC->name))
            goto done;
        if (wl_display_roundtrip(connection.display) < 0
            || !headC->finished || headA->scale_changes != scale_changes
            || events.succeeded_count || events.failed_count || events.cancelled_count)
            goto done;
        if (!txn_named_action(output_management_recreate_named, headB->name))
            goto done;
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count || events.failed_count != 1
            || events.cancelled_count)
            goto done;
        zwlr_output_configuration_v1_destroy(configuration);
        configuration = NULL;
        int survivors_rendered = 0;
        if (!invoke_on_server_thread(output_management_render_all, &survivors_rendered)
            || survivors_rendered != 2)
            goto done;
        if (wl_display_roundtrip(connection.display) < 0
            || !txn_read_state(&after))
            goto done;
        if (headA->scale_changes != scale_changes
            || after.output_count != 2 || after.head_count != 2
            || after.layout_count != 2 || after.active_layout_count != 2
            || !after.primary_exists || !after.primary_enabled)
            goto done;
        const char *survivors[2] = { headA->name, headB->name };
        for (int i = 0; i < 2; ++i) {
            const int beforeIdx = txn_state_find(&before, survivors[i]);
            const int afterIdx = txn_state_find(&after, survivors[i]);
            if (afterIdx < 0
                || !txn_head_equal(&before.heads[beforeIdx], &after.heads[afterIdx]))
                goto done;
        }
        if (wl_display_roundtrip(connection.display) < 0)
            goto done;

        txn_reset_results(&events);
        configuration = txn_create_configuration(&events);
        if (!configuration)
            goto done;
        const int idxA = txn_state_find(&before, headA->name);
        const int idxB = txn_state_find(&before, headB->name);
        const int nextA = txn_other_scale(before.heads[idxA].scale_milli);
        const int nextB = txn_other_scale(before.heads[idxB].scale_milli);
        if (!txn_enable_head(configuration, headA,
                             before.heads[idxA].desktop_x,
                             before.heads[idxA].desktop_y,
                             nextA, before.heads[idxA].transform)
            || !txn_enable_head(configuration, headB,
                                before.heads[idxB].desktop_x,
                                before.heads[idxB].desktop_y,
                                nextB, before.heads[idxB].transform))
            goto done;
        zwlr_output_configuration_v1_apply(configuration);
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count || events.failed_count || events.cancelled_count)
            goto done;
        int rendered = 0;
        if (!invoke_on_server_thread(output_management_render_all, &rendered) || rendered < 2)
            goto done;
        if (wl_display_roundtrip(connection.display) < 0
            || events.succeeded_count != 1 || events.failed_count || events.cancelled_count)
            goto done;
        zwlr_output_configuration_v1_destroy(configuration);
        configuration = NULL;
        if (wl_display_roundtrip(connection.display) < 0
            || !txn_read_state(&after))
            goto done;
        const int afterA = txn_state_find(&after, headA->name);
        const int afterB = txn_state_find(&after, headB->name);
        if (afterA < 0 || afterB < 0
            || after.heads[afterA].scale_milli != nextA
            || after.heads[afterB].scale_milli != nextB
            || after.heads[afterA].pending_state || after.heads[afterB].pending_state
            || after.output_count != 2 || after.active_layout_count != 2)
            goto done;
    }

    // 7. The original screen disappears after its replacement has committed.
    stage = 9;
    if (!txn_named_action(output_management_disable_named, headB->name))
        goto done;
    txn_reset_results(&events);
    configuration = txn_create_configuration(&events);
    if (!configuration || !txn_enable_head(configuration, headB, 0, 0, 1000, 0))
        goto done;
    zwlr_output_configuration_v1_disable_head(configuration, headA->head);
    zwlr_output_configuration_v1_apply(configuration);
    if (wl_display_roundtrip(connection.display) < 0
        || events.succeeded_count || events.failed_count || events.cancelled_count
        || !txn_read_state(&before))
        goto done;
    const int replacement = txn_state_find(&before, headB->name);
    if (replacement < 0 || !before.heads[replacement].enabled
        || !txn_named_action(output_management_unplug_named, headA->name))
        goto done;
    if (wl_display_roundtrip(connection.display) < 0
        || events.succeeded_count || events.failed_count != 1 || events.cancelled_count
        || !headA->finished || !txn_read_state(&after)
        || after.head_count != 1 || !after.heads[0].enabled || !after.heads[0].active
        || !after.heads[0].layout_member || after.heads[0].pending_state
        || !after.primary_enabled || strcmp(after.primary_name, headB->name) != 0)
        goto done;
    result = 0;

done:
    if (result) {
        txn_read_state(&after);
        fprintf(stderr,
                "wlr-output-management transaction failure at stage %d: heads=%d serial=%u "
                "results=(succeeded=%d failed=%d cancelled=%d) outputs=%d layout=%d active=%d "
                "primary=%d/%d pending=%d\n",
                stage, events.head_count, events.serial, events.succeeded_count,
                events.failed_count, events.cancelled_count, after.output_count,
                after.layout_count, after.active_layout_count, after.primary_exists,
                after.primary_enabled, after.head_count ? after.heads[0].pending_state : 0);
    }
    if (configuration)
        zwlr_output_configuration_v1_destroy(configuration);
    for (int i = 0; i < events.head_count && i < TXN_MAX_HEADS; ++i) {
        if (events.heads[i].head && !events.heads[i].finished)
            zwlr_output_head_v1_release(events.heads[i].head);
    }
    if (manager)
        wl_proxy_destroy((struct wl_proxy *)manager);
    if (connection.display)
        client_disconnect(&connection);
    return result;
}

/*
 * The transform is committed later than the rest of the configuration: the
 * rotation animation stages it at its half-way point (SourceOutput.qml) and the
 * frame it then schedules commits it. Poll the compositor until one of the
 * requested frames has landed, so the assertion below still checks the real
 * committed transform instead of racing the animation's 100 ms timer.
 */
static int wait_for_committed_transform(struct output_management_server_state *state, int transform)
{
    for (int attempt = 0; attempt < 100; ++attempt) {
        invoke_on_server_thread(output_management_render, NULL);
        if (!read_server_state(state))
            return 0;
        if (state->output_count == 1 && state->transform == transform)
            return 1;
        struct timespec delay = { 0, 20 * 1000 * 1000 };
        nanosleep(&delay, NULL);
    }
    // Keep the last state for the failure diagnostic.
    read_server_state(state);
    return 0;
}

static struct zwlr_output_configuration_v1 *create_enabled_configuration(
    struct zwlr_output_manager_v1 *manager, struct output_events *events, int x, int y,
    int32_t transform, wl_fixed_t scale)
{
    struct zwlr_output_configuration_v1 *configuration =
        zwlr_output_manager_v1_create_configuration(manager, events->serial);
    if (!configuration)
        return NULL;

    zwlr_output_configuration_v1_add_listener(configuration, &configuration_listener, events);
    struct zwlr_output_configuration_head_v1 *head =
        zwlr_output_configuration_v1_enable_head(configuration, events->head);
    if (!head) {
        zwlr_output_configuration_v1_destroy(configuration);
        return NULL;
    }

    /* The headless backend has no advertised fixed mode. Use its real 1920x1080 custom mode. */
    zwlr_output_configuration_head_v1_set_custom_mode(head, 1920, 1080, 0);
    zwlr_output_configuration_head_v1_set_position(head, x, y);
    zwlr_output_configuration_head_v1_set_transform(head, transform);
    zwlr_output_configuration_head_v1_set_scale(head, scale);
    zwlr_output_configuration_head_v1_set_adaptive_sync(
        head, ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_DISABLED);
    return configuration;
}

int protocol_test_run(const char *socket_name)
{
    struct client_connection connection;
    struct zwlr_output_manager_v1 *manager = NULL;
    struct output_events events = { 0 };
    struct output_management_server_state state = { 0 };
    int stage = 0;
    int result = 1;

    if (!client_connect(&connection, socket_name))
        return 1;

    manager = client_bind(&connection, "zwlr_output_manager_v1",
                                 &zwlr_output_manager_v1_interface, 4);
    if (!manager)
        goto done;
    stage = 1;
    zwlr_output_manager_v1_add_listener(manager, &manager_listener, &events);
    if (wl_display_roundtrip(connection.display) < 0 || !events.head || !events.manager_done_count
        || !events.head_name_count || !events.head_description_count || !events.head_enabled_count
        || !events.head_current_mode_count || !events.head_position_count || !events.head_transform_count
        || !events.head_scale_count || !events.head_adaptive_sync_count || !events.mode
        || !events.mode_size_count)
        goto done;

    stage = 2;
    struct zwlr_output_configuration_v1 *configuration =
        create_enabled_configuration(manager, &events, 0, 0, WL_OUTPUT_TRANSFORM_NORMAL,
                                     wl_fixed_from_int(1));
    if (!configuration)
        goto done;
    stage = 3;
    zwlr_output_configuration_v1_test(configuration);
    if (wl_display_roundtrip(connection.display) < 0 || events.configuration_succeeded_count != 1
        || events.configuration_failed_count || events.configuration_cancelled_count) {
        zwlr_output_configuration_v1_destroy(configuration);
        goto done;
    }
    zwlr_output_configuration_v1_destroy(configuration);
    if (wl_display_roundtrip(connection.display) < 0)
        goto done;

    stage = 4;
    configuration = zwlr_output_manager_v1_create_configuration(manager, events.serial);
    if (!configuration)
        goto done;
    zwlr_output_configuration_v1_add_listener(configuration, &configuration_listener, &events);
    zwlr_output_configuration_v1_disable_head(configuration, events.head);
    stage = 5;
    zwlr_output_configuration_v1_test(configuration);
    if (wl_display_roundtrip(connection.display) < 0 || events.configuration_succeeded_count != 2
        || events.configuration_failed_count || events.configuration_cancelled_count) {
        zwlr_output_configuration_v1_destroy(configuration);
        goto done;
    }
    zwlr_output_configuration_v1_destroy(configuration);
    if (wl_display_roundtrip(connection.display) < 0)
        goto done;

    stage = 6;
    configuration = create_enabled_configuration(manager, &events, 37, 53, WL_OUTPUT_TRANSFORM_90,
                                                 wl_fixed_from_int(2));
    if (!configuration)
        goto done;
    stage = 7;
    zwlr_output_configuration_v1_apply(configuration);
    if (wl_display_roundtrip(connection.display) < 0
        || !invoke_on_server_thread(output_management_render, NULL)
        || wl_display_roundtrip(connection.display) < 0 || events.configuration_succeeded_count != 3
        || events.configuration_failed_count || events.configuration_cancelled_count) {
        zwlr_output_configuration_v1_destroy(configuration);
        goto done;
    }
    zwlr_output_configuration_v1_destroy(configuration);
    if (wl_display_roundtrip(connection.display) < 0)
        goto done;
    stage = 8;
    if (!wait_for_committed_transform(&state, WL_OUTPUT_TRANSFORM_90) || state.output_count != 1
        || !state.enabled || state.x || state.y || state.scale_milli != 2000
        || events.position_x || events.position_y)
        goto done;
    // Dispatch the events the commit produced (a new serial for the next
    // configuration) before creating it.
    if (wl_display_roundtrip(connection.display) < 0)
        goto done;

    stage = 9;
    configuration = create_enabled_configuration(manager, &events, 0, 0, WL_OUTPUT_TRANSFORM_NORMAL,
                                                 wl_fixed_from_int(1));
    if (!configuration)
        goto done;
    stage = 10;
    zwlr_output_configuration_v1_apply(configuration);
    if (wl_display_roundtrip(connection.display) < 0
        || !invoke_on_server_thread(output_management_render, NULL)
        || wl_display_roundtrip(connection.display) < 0 || events.configuration_succeeded_count != 4
        || events.configuration_failed_count || events.configuration_cancelled_count) {
        zwlr_output_configuration_v1_destroy(configuration);
        goto done;
    }
    zwlr_output_configuration_v1_destroy(configuration);
    if (wl_display_roundtrip(connection.display) < 0)
        goto done;
    stage = 11;
    if (!wait_for_committed_transform(&state, WL_OUTPUT_TRANSFORM_NORMAL) || state.x || state.y
        || state.scale_milli != 1000)
        goto done;

    stage = 12;
    for (int transform = WL_OUTPUT_TRANSFORM_FLIPPED;
         transform <= WL_OUTPUT_TRANSFORM_FLIPPED_270; ++transform) {
        configuration = create_enabled_configuration(manager, &events, 0, 0, transform,
                                                     wl_fixed_from_int(1));
        if (!configuration)
            goto done;
        const int failures = events.configuration_failed_count;
        zwlr_output_configuration_v1_test(configuration);
        const int rc = wl_display_roundtrip(connection.display);
        zwlr_output_configuration_v1_destroy(configuration);
        if (rc < 0 || events.configuration_failed_count != failures + 1
            || events.configuration_succeeded_count != 4 || events.configuration_cancelled_count)
            goto done;
    }

    stage = 13;
    zwlr_output_manager_v1_stop(manager);
    if (wl_display_roundtrip(connection.display) < 0 || events.manager_finished_count != 1)
        goto done;

    if (events.mode) {
        zwlr_output_mode_v1_release(events.mode);
        events.mode = NULL;
    }
    if (events.head) {
        zwlr_output_head_v1_release(events.head);
        events.head = NULL;
    }
    if (manager) {
        wl_proxy_destroy((struct wl_proxy *)manager);
        manager = NULL;
    }
    client_disconnect(&connection);

    result = run_transaction_scenarios(socket_name);
    if (result)
        stage = 13;

done:
    if (result) {
        read_server_state(&state);
        TEST_ERROR(
                "wlr-output-management failure at stage %d: serial=%u events=(head=%p mode=%p done=%d finished=%d name=%d description=%d enabled=%d current-mode=%d position=%d transform=%d scale=%d adaptive-sync=%d mode-size=%d mode-refresh=%d succeeded=%d failed=%d cancelled=%d) server=(outputs=%d enabled=%d position=%d,%d transform=%d scale-milli=%d pending=%d/%d/%d request=%d/%d/%d/%d)\n",
                stage, events.serial, (void *)events.head, (void *)events.mode,
                events.manager_done_count, events.manager_finished_count, events.head_name_count,
                events.head_description_count, events.head_enabled_count,
                events.head_current_mode_count, events.head_position_count,
                events.head_transform_count, events.head_scale_count,
                events.head_adaptive_sync_count, events.mode_size_count,
                events.mode_refresh_count, events.configuration_succeeded_count,
                events.configuration_failed_count, events.configuration_cancelled_count,
                state.output_count, state.enabled, state.x, state.y,
                state.transform, state.scale_milli, state.pending_state,
                state.pending_transform, state.pending_scale_milli,
                state.request_count, state.last_request_test,
                state.last_request_transform, state.last_request_scale_milli);
    }
    if (manager)
        wl_proxy_destroy((struct wl_proxy *)manager);
    client_disconnect(&connection);
    return result;
}
