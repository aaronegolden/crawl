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
#include "monster-type.h"
#include "mpr.h"
#include "show.h"
#include "spell-type.h"
#include "unique-item-status-type.h"
#include "xp-tracking-type.h"

#define MP_PLAYER_ID_KEY "mp_player_id"
#define MP_LAST_DAMAGE_PID_KEY "mp_last_dmg_pid"

class actor;
struct dolls_data;
class monster;
class player;

// Host / process lifecycle
void mp_init_host();
void mp_host_entered_dungeon();
void mp_shutdown();
bool mp_mark_host_hangup();
bool mp_host_seen_hups();

// Current thread / player queries
int mp_current_player_id();
bool mp_is_guest_thread();
bool mp_is_active_multiplayer();
bool mp_in_foreign_context();
string mp_current_player_name();

// Cooperative lock handoff around blocking socket I/O
int mp_get_wakeup_fd();
void mp_release_lock_for_io();
void mp_reacquire_lock_after_io();
bool mp_should_abort_io();
void mp_drain_wakeup_and_redraw();
void mp_check_pending_death();

// Shared dlua / critical-section guards (dlua is a single Lua VM shared across
// threads; never release g_mp_mutex while inside dlua or mid-load_level()).
void mp_dlua_enter();
void mp_dlua_exit();
bool mp_in_dlua();
bool mp_in_non_yieldable_section();
void mp_defer_more(bool user_forced);
void mp_flush_deferred_more();

struct MPDluaScope
{
    MPDluaScope() { mp_dlua_enter(); }
    ~MPDluaScope() { mp_dlua_exit(); }
};

// Guest join / disconnect control messages (from WebTiles server)
void mp_handle_join_request(const string& username, const string& guest_sock_path);
void mp_handle_disconnect_request(const string& username);

// Multi-level env cache & persistence hooks (called from files.cc / stairs.cc)
bool mp_before_load_level(const level_id& old_level, const level_id& new_level,
                          load_mode_type load_mode);
void mp_after_load_level(const level_id& new_level, dungeon_feature_type stair_taken);
bool mp_is_level_shared(const level_id& lid);
bool mp_is_level_active(const level_id& lid);
void mp_excursion_go_to(const level_id& original, const level_id& next);
void mp_clear_guest_save_ptr();
void mp_purge_stale_avatars();
void mp_save_this_guest(bool commit);
void mp_save_all_guests_and_levels();
void mp_on_save_closed();

// Host survival / guest takeover helpers
bool mp_has_other_living_players();
bool mp_has_open_shared_save();
void mp_host_wait_for_guests();

// Player avatar helpers (remote teammates represented as friendly monsters)
bool mp_is_player_avatar(const monster& mon);
int mp_avatar_player_id(const monster& mon);
int mp_avatar_hurt(monster& avatar, const actor* agent, int amount,
                   beam_type flavour, kill_method_type kill_type);
void mp_avatar_notify_message(const monster& avatar, const string& msg);
bool mp_get_player_doll(int pid, dolls_data& out_doll);

// Extended sight & consensus-gated independent clocks
set<int> mp_get_coupled_players(int pid);
void mp_apply_extended_sight(layers_type layers);
int mp_monster_allowed_aut(const monster& mon, int player_dt);
bool mp_monster_can_act(const monster& mon);
void mp_after_monster_moved(monster& mon);
void mp_world_reacts();
vector<player*> mp_other_living_players_on_current_level();
bool mp_has_entered_portal(const level_id& lid, const coord_def& pos);
bool mp_record_portal_entry_and_should_close(const level_id& lid, const coord_def& pos,
                                             branch_type dest_br);
bool mp_has_open_portal_to_branch(branch_type br);
int mp_scale_level_turn_ticks(int ticks);

// Shared co-op progression
void mp_share_exp(int experience, xp_tracking_type xp_tracking);
void mp_share_gold(int new_gold);
void mp_share_spells(const vector<spell_type>& spells);
void mp_share_rune(rune_type rune);
void mp_share_orb();
void mp_share_item_id(object_class_type base_type, int sub_type);
void mp_share_level_visited(const level_id& level);
bool mp_party_has_orb();
bool mp_monster_should_goldify(const monster& mons);

// Death & victory
void mp_notify_player_died(kill_method_type kill_type, const string& killer_name);
void mp_record_note(const string& place, int turn, const string& text);
void mp_record_morgue(const string& morgue_basename);
void mp_finalize_party_chronicle();
void mp_broadcast_message(const string& msg, int exclude_pid = -1);
void mp_broadcast_visible_message(const coord_def& where, const string& msg,
                                  msg_channel_type channel = MSGCH_PLAIN,
                                  int param = 0);

// Per-monster cleanup across all players (constriction, beholders, fearmongers)
void mp_clear_constricted_by(mid_t constrictor_mid);
void mp_clear_constricting_target(mid_t victim_mid);
void mp_on_monster_removed(monster& mons);

// Shared world-generation uniqueness state (uniques, unrandarts, vaults)
void mp_sync_worldgen_before_builder();
void mp_sync_worldgen_after_builder();
void mp_share_unique_creature(monster_type mt, bool created);
void mp_share_unique_item(int unrand_idx, unique_item_status_type status);

// Live teammate status & position snapshot for WebTiles clients
struct MPTeammateInfo
{
    string name;
    string place;
    int depth = 0;
    bool same_level = false;
    coord_def pos;
    int hp = 0;
    int hp_max = 0;
};
vector<MPTeammateInfo> mp_get_teammates();

// Guest entry point for main game loop (implemented in main.cc)
void mp_run_guest_game_loop();

#endif // MULTIPLAYER
