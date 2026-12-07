/*
 * StreamSpook for OBS
 * Copyright (C) 2026 Fortyworks
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version. See LICENSE for details.
 */
/* 同時配信の追加の送り先。メインの配信のエンコーダーを使い回して、もう 1 本の RTMP へ送る（relay.c） */
#pragma once

#include <stdbool.h>

/* obs_module_post_load から呼ぶ（obs-websocket と obs-frontend-api が先に読み込まれている必要がある） */
void relay_init(void);

/* obs_module_unload から呼ぶ */
void relay_shutdown(void);

/* 要求を足せたか（host_info の features.relay） */
bool relay_available(void);
