/**
 * @file
 * @brief Authoritative multiplayer engine for WebTiles DCSS.
 **/

#pragma once

#ifdef MULTIPLAYER

#include <set>
#include <string>
#include <vector>

#include "beam-type.h"
#include "branch-type.h"
#include "coord-def.h"
#include "dungeon-feature-type.h"
#include "files.h"
#include "item-prop-enum.h"
#include "kill-method-type.h"
#include "level-id.h"
#include "show.h"
#include "spell-type.h"
#include "xp-tracking-type.h"

#define MP_PLAYER_ID_KEY "mp_player_id"
#define MP_LAST_DAMAGE_PID_KEY "mp_last_dmg_pid"

class actor;
struct dolls_data;
class monster;

// Host / process lifecycle
void mp_init_host();
void mp_host_entered_dungeon();
void mp_shutdown();

// Current thread / player queries
int mp_current_player_id();
bool mp_is_guest_thread();
bool mp_is_active_multiplayer();
string mp_current_player_name();

// Cooperative lock handoff around blocking socket I/O
int mp_get_wakeup_fd();
void mp_release_lock_for_io();
void mp_reacquire_lock_after_io();
void mp_drain_wakeup_and_redraw();
void mp_check_pending_death();

// Broadcast messaging
void mp_broadcast_message(const string& msg, int exclude_pid = -1);

#endif // MULTIPLAYER
