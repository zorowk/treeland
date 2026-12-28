// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#define OUTPUT_MANAGEMENT_TRANSACTION_MAX_HEADS 8

struct output_management_named_request {
    char name[64];
    int result;
};

struct output_management_transaction_head {
    char name[64];
    int enabled;
    int active;
    int layout_member;
    int transform;
    int scale_milli;
    int desktop_x;
    int desktop_y;
    int desktop_width;
    int desktop_height;
    int pending_state;
    int pending_scale_milli;
};

struct output_management_transaction_state {
    int output_count;
    int head_count;
    int layout_count;
    int active_layout_count;
    int primary_exists;
    int primary_enabled;
    char primary_name[64];
    struct output_management_transaction_head heads[OUTPUT_MANAGEMENT_TRANSACTION_MAX_HEADS];
};

struct output_management_server_state {
    int output_count;
    int x;
    int y;
    int enabled;
    int transform;
    int scale_milli;
    int pending_state;
    int pending_transform;
    int pending_scale_milli;
    int request_count;
    int last_request_test;
    int last_request_transform;
    int last_request_scale_milli;
};
