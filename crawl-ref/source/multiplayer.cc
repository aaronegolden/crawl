/**
 * @file
 * @brief Authoritative multiplayer engine for WebTiles DCSS.
 **/

#include "AppHdr.h"

#ifdef MULTIPLAYER

#include "multiplayer.h"

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <set>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "act-iter.h"
#include "areas.h"
#include "cio.h"
#include "clua.h"
#include "coordit.h"
#include "delay.h"
#include "dgn-event.h"
#include "dgn-overview.h"
#include "dungeon.h"
#include "end.h"
#include "env.h"
#include "files.h"
#include "fineff.h"
#include "ghost.h"
#include "god-companions.h"
#include "god-passive.h"
#include "hints.h"
#include "initfile.h"
#include "item-name.h"
#include "item-prop.h"
#include "item-status-flag-type.h"
#include "items.h"
#include "jobs.h"
#include "level-state-type.h"
#include "libutil.h"
#include "los.h"
#include "losglobal.h"
#include "macro.h"
#include "map-knowledge.h"
#include "message.h"
#include "mon-act.h"
#include "mon-place.h"
#include "mon-util.h"
#include "monster.h"
#include "newgame.h"
#include "ng-setup.h"
#include "options.h"
#include "ouch.h"
#include "output.h"
#include "package.h"
#include "player-reacts.h"
#include "player.h"
#include "quiver.h"
#include "religion.h"
#include "shopping.h"
#include "show.h"
#include "skills.h"
#include "species.h"
#include "spl-book.h"
#include "stash.h"
#include "state.h"
#include "stringutil.h"
#include "terrain.h"
#include "tile-env.h"
#include "tiledoll.h"
#include "tilemcache.h"
#include "tilepick-p.h"
#include "tileview.h"
#include "tileweb.h"
#include "timed-effects.h"
#include "travel.h"
#include "ui.h"
#include "unwind.h"
#include "view.h"
#include "viewgeom.h"

// Defined in main.cc
void world_reacts();

namespace {

// Per-player volatile state on a shared floor.
// Dungeon map knowledge (map_seen, map_knowledge, tile_env.bk_*) is SHARED
// across the co-op party so teammates see each other's exploration and can
// auto-travel to anything another player discovers!
struct MPPlayerLevelView
{
    set<coord_def> visible;
    invis_monster_knowledge invis_knowledge;
    vector<coord_def> travel_trail;
    unsigned int dactions_done = 0;

    void swap_out(crawl_environment& e)
    {
        // Clear this player's live visibility flags (keep MAP_SEEN_FLAG shared!)
        for (const coord_def& c : e.visible)
            if (in_bounds(c))
                e.map_knowledge(c).flags &= ~MAP_VISIBLE_FLAG;
        std::swap(visible, e.visible);
        std::swap(invis_knowledge, e.invis_knowledge);
        std::swap(travel_trail, e.travel_trail);
        std::swap(dactions_done, e.dactions_done);
    }

    void swap_in(crawl_environment& e)
    {
        std::swap(visible, e.visible);
        std::swap(invis_knowledge, e.invis_knowledge);
        std::swap(travel_trail, e.travel_trail);
        std::swap(dactions_done, e.dactions_done);
        for (const coord_def& c : e.visible)
            if (in_bounds(c))
                e.map_knowledge(c).flags |= MAP_VISIBLE_FLAG;
    }
};

struct MPActiveLevel
{
    level_id id;
    unique_ptr<crawl_environment> lvl_env;
    unique_ptr<crawl_tile_environment> lvl_tile_env;
    unique_ptr<dgn_event_dispatcher> lvl_dungeon_events;
    mp_globallos_ctx* globallos = nullptr;
    set<int> players_present;
    int view_owner_pid = -1;
    // Fractional aut remainder for monsters seen by N >= 2 players (dt / N)
    map<mid_t, int> monster_aut_rem;

    ~MPActiveLevel()
    {
        if (globallos)
            mp_destroy_globallos(globallos);
    }
};

struct MPPlayer
{
    int id = -1;
    mid_t avatar_mid = 0;
    string username;
    string socket_path;
    bool is_host = false;
    bool connected = true;
    bool in_dungeon = false;
    bool alive = true;
    bool escaped = false;
    bool waiting_for_turn = false;
    bool needs_redraw = false;

    // Pending death triggered while another player/monster was acting
    bool pending_death = false;
    kill_method_type pending_death_cause = KILLED_BY_MONSTER;
    string pending_death_source;

    // Per-player owned globals
    player* p_you = nullptr;
    game_options* p_options = nullptr;
    game_state* p_crawl_state = nullptr;
    CLua* p_clua = nullptr;
    crawl_view_geometry* p_crawl_view = nullptr;
    TravelCache* p_travel_cache = nullptr;
    StashTracker* p_stash = nullptr;
    mcache_manager* p_mcache = nullptr;
    ShoppingList* p_shopping_list = nullptr;
    map<mid_t, companion>* p_companion_list = nullptr;
    vector<apostle_data>* p_apostles = nullptr;
    vector<xom_guardian_data>* p_xom_guardians = nullptr;
    mp_message_ctx* p_msg = nullptr;
    unique_ptr<TilesFramework> p_tiles;
    dolls_data player_doll_base;
    dolls_data equipped_doll;
    bool has_equipped_doll = false;

    // Scratch env/tile_env for before entering / after leaving the dungeon
    unique_ptr<crawl_environment> scratch_env;
    unique_ptr<crawl_tile_environment> scratch_tile_env;
    unique_ptr<dgn_event_dispatcher> scratch_dungeon_events;
    mp_globallos_ctx* scratch_globallos = nullptr;

    // Isolated scratch env for level_excursion (never clobbers live shared levels!)
    bool in_excursion = false;
    level_id excursion_level;
    unique_ptr<crawl_environment> excursion_env;
    unique_ptr<crawl_tile_environment> excursion_tile_env;
    unique_ptr<dgn_event_dispatcher> excursion_dungeon_events;
    mp_globallos_ctx* excursion_globallos = nullptr;

    map<level_id, unique_ptr<MPPlayerLevelView>> level_views;

    level_id current_level;
    int next_act_time = 0;
    int last_acted_seq = 0;
    bool in_coupled_group = false;

    int wakeup_pipe[2] = {-1, -1};
    std::thread worker;

    ~MPPlayer()
    {
        if (scratch_globallos)
            mp_destroy_globallos(scratch_globallos);
        if (excursion_globallos)
            mp_destroy_globallos(excursion_globallos);
    }
};

// Giant Cooperative Lock: only one player thread runs DCSS code at a time.
std::mutex g_mp_mutex;
std::unique_lock<std::mutex> g_mp_main_lock(g_mp_mutex, std::defer_lock);
std::condition_variable g_mp_cv;

thread_local int tl_my_pid = 0;
int g_active_pid = 0;
bool g_mp_initialized = false;
bool g_mp_shutting_down = false;

// Active players & levels
vector<unique_ptr<MPPlayer>> g_players;
map<level_id, unique_ptr<MPActiveLevel>> g_levels;
package* g_shared_save = nullptr;

// Shared co-op party state
int g_shared_gold = 0;
FixedBitVector<NUM_RUNE_TYPES> g_shared_runes;
FixedBitVector<NUM_SPELLS> g_shared_spells;
set<level_id> g_shared_visited_levels;
bool g_shared_orb = false;
bool g_in_share_sync = false;

static void _signal_wakeup(MPPlayer& p)
{
    if (p.wakeup_pipe[1] >= 0)
    {
        char b = 1;
        ssize_t r = write(p.wakeup_pipe[1], &b, 1);
        UNUSED(r);
    }
}

static void _drain_wakeup(MPPlayer& p)
{
    if (p.wakeup_pipe[0] >= 0)
    {
        char buf[64];
        while (read(p.wakeup_pipe[0], buf, sizeof(buf)) > 0)
            ;
    }
}

static void _init_wakeup_pipe(MPPlayer& p)
{
    if (pipe(p.wakeup_pipe) == 0)
    {
        fcntl(p.wakeup_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(p.wakeup_pipe[1], F_SETFL, O_NONBLOCK);
        fcntl(p.wakeup_pipe[0], F_SETFD, FD_CLOEXEC);
        fcntl(p.wakeup_pipe[1], F_SETFD, FD_CLOEXEC);
    }
}

static MPPlayerLevelView& _get_level_view(MPPlayer& p, const level_id& lid)
{
    auto it = p.level_views.find(lid);
    if (it == p.level_views.end())
    {
        auto v = make_unique<MPPlayerLevelView>();
        auto& ref = *v;
        p.level_views[lid] = std::move(v);
        return ref;
    }
    return *it->second;
}

static void _mp_switch_to(int target_pid)
{
    if (!g_mp_initialized || g_active_pid == target_pid)
        return;
    ASSERT(target_pid >= 0 && target_pid < (int)g_players.size());

    MPPlayer& old = *g_players[g_active_pid];
    MPPlayer& cur = *g_players[target_pid];

    // 1. Save outgoing player's TilesFramework, doll, & per-level view
    tiles.swap_with(*old.p_tiles);
    old.player_doll_base = player_doll;
    if (old.in_dungeon && old.p_you)
    {
        old.equipped_doll = player_doll;
        fill_doll_equipment(old.equipped_doll);
        old.has_equipped_doll = true;
    }

    if (old.in_dungeon)
    {
        auto it = g_levels.find(old.current_level);
        if (it != g_levels.end())
        {
            MPActiveLevel& old_lvl = *it->second;
            if (!old.in_excursion && old_lvl.view_owner_pid == old.id)
            {
                _get_level_view(old, old.current_level)
                    .swap_out(*old_lvl.lvl_env);
                old_lvl.view_owner_pid = -1;
            }
        }
    }

    // 2. Switch global pointers to incoming player
    real_you = cur.p_you;
    real_Options = cur.p_options;
    real_crawl_state = cur.p_crawl_state;
    real_clua = cur.p_clua;
    real_crawl_view = cur.p_crawl_view;
    real_travel_cache = cur.p_travel_cache;
    real_StashTrack = cur.p_stash;
    real_mcache = cur.p_mcache;
    real_shopping_list = cur.p_shopping_list;
    real_companion_list = cur.p_companion_list;
    real_apostles = cur.p_apostles;
    real_xom_guardians = cur.p_xom_guardians;
    mp_set_message_ctx(cur.p_msg);

    tiles.swap_with(*cur.p_tiles);
    player_doll = cur.player_doll_base;

    if (cur.in_excursion && cur.excursion_env)
    {
        real_env = cur.excursion_env.get();
        real_tile_env = cur.excursion_tile_env.get();
        real_dungeon_events = cur.excursion_dungeon_events.get();
        mp_set_globallos(cur.excursion_globallos);
    }
    else if (cur.in_dungeon)
    {
        auto it = g_levels.find(cur.current_level);
        if (it != g_levels.end())
        {
            MPActiveLevel& cur_lvl = *it->second;
            real_env = cur_lvl.lvl_env.get();
            real_tile_env = cur_lvl.lvl_tile_env.get();
            real_dungeon_events = cur_lvl.lvl_dungeon_events.get();
            mp_set_globallos(cur_lvl.globallos);

            if (cur_lvl.view_owner_pid != cur.id)
            {
                if (cur_lvl.view_owner_pid != -1)
                {
                    MPPlayer& prev_owner = *g_players[cur_lvl.view_owner_pid];
                    _get_level_view(prev_owner, cur.current_level)
                        .swap_out(*cur_lvl.lvl_env);
                }
                _get_level_view(cur, cur.current_level)
                    .swap_in(*cur_lvl.lvl_env);
                cur_lvl.view_owner_pid = cur.id;
            }
        }
    }
    else
    {
        real_env = cur.scratch_env.get();
        real_tile_env = cur.scratch_tile_env.get();
        real_dungeon_events = cur.scratch_dungeon_events.get();
        mp_set_globallos(cur.scratch_globallos);
    }

    g_active_pid = target_pid;
}

class MPContextGuard
{
public:
    explicit MPContextGuard(int target_pid) : prev_pid(g_active_pid)
    {
        if (target_pid != prev_pid)
            _mp_switch_to(target_pid);
    }
    ~MPContextGuard()
    {
        if (g_active_pid != prev_pid)
            _mp_switch_to(prev_pid);
    }
private:
    int prev_pid;
};

} // namespace

// =========================================================================
// Public API
// =========================================================================

void mp_init_host()
{
    if (g_mp_initialized)
        return;

    tl_my_pid = 0;
    g_active_pid = 0;

    auto host = make_unique<MPPlayer>();
    host->id = 0;
    host->is_host = true;
    host->connected = true;
    host->alive = true;
    host->p_you = real_you;
    host->p_options = real_Options;
    host->p_crawl_state = real_crawl_state;
    host->p_clua = real_clua;
    host->p_crawl_view = real_crawl_view;
    host->p_travel_cache = real_travel_cache;
    host->p_stash = real_StashTrack;
    host->p_mcache = real_mcache;
    host->p_shopping_list = real_shopping_list;
    host->p_companion_list = real_companion_list;
    host->p_apostles = real_apostles;
    host->p_xom_guardians = real_xom_guardians;
    host->p_msg = mp_get_message_ctx();
    host->p_tiles = make_unique<TilesFramework>(); // holds inactive slot when switched away
    host->scratch_env = make_unique<crawl_environment>();
    host->scratch_env->level_map_ids.init(INVALID_MAP_INDEX);
    host->scratch_tile_env = make_unique<crawl_tile_environment>();
    host->scratch_dungeon_events = make_unique<dgn_event_dispatcher>();
    host->scratch_globallos = mp_create_globallos();
    _init_wakeup_pipe(*host);
    tiles.m_wakeup_fd = host->wakeup_pipe[0];

    g_players.push_back(std::move(host));
    g_mp_main_lock.lock();
    g_mp_initialized = true;
}

void mp_host_entered_dungeon()
{
    if (!g_mp_initialized)
        return;

    MPPlayer& host = *g_players[0];
    host.username = you.your_name;
    host.in_dungeon = true;
    host.current_level = level_id::current();
    host.player_doll_base = player_doll;
    host.equipped_doll = player_doll;
    fill_doll_equipment(host.equipped_doll);
    host.has_equipped_doll = true;
    g_shared_save = you.save;

    // Seed shared party state from host
    g_shared_gold = you.gold;
    g_shared_runes = you.runes;
    g_shared_spells = you.spell_library;
    g_shared_orb = player_has_orb();
    g_shared_visited_levels.insert(host.current_level);
    if (you.props.exists("visited_levels"))
    {
        for (const auto& kv : you.props["visited_levels"].get_table())
        {
            try
            {
                level_id lid = level_id::parse_level_id(kv.first);
                if (lid.is_valid())
                    g_shared_visited_levels.insert(lid);
            }
            catch (...) {}
        }
    }

    // Register host's current env / tile_env / dungeon_events / globallos into g_levels
    auto lvl = make_unique<MPActiveLevel>();
    lvl->id = host.current_level;
    lvl->lvl_env.reset(real_env);
    lvl->lvl_tile_env.reset(real_tile_env);
    lvl->lvl_dungeon_events.reset(real_dungeon_events);
    lvl->globallos = mp_get_globallos();
    lvl->players_present.insert(0);
    lvl->view_owner_pid = 0;

    g_levels[host.current_level] = std::move(lvl);
    tiles.set_ui_state(UI_NORMAL);
    g_mp_cv.notify_all();
}

void mp_shutdown()
{
    if (!g_mp_initialized)
        return;

    g_mp_shutting_down = true;
    for (auto& p : g_players)
    {
        p->connected = false;
        _signal_wakeup(*p);
    }
    g_mp_cv.notify_all();

    // Release main lock so guest threads can wake up, close their sockets,
    // and join cleanly BEFORE exit() runs static destructors!
    if (g_mp_main_lock.owns_lock())
        g_mp_main_lock.unlock();

    for (size_t i = 1; i < g_players.size(); ++i)
    {
        if (g_players[i]->worker.joinable())
            g_players[i]->worker.join();
    }

    g_mp_main_lock.lock();
    _mp_switch_to(0);
}

int mp_current_player_id()
{
    return tl_my_pid;
}

bool mp_is_guest_thread()
{
    return g_mp_initialized && tl_my_pid != 0;
}

bool mp_is_active_multiplayer()
{
    return g_mp_initialized && g_players.size() > 1;
}

string mp_current_player_name()
{
    if (!g_mp_initialized || tl_my_pid < 0 || tl_my_pid >= (int)g_players.size())
        return you.your_name;
    if (!you.your_name.empty())
        return you.your_name;
    return g_players[tl_my_pid]->username;
}

int mp_get_wakeup_fd()
{
    if (!g_mp_initialized || tl_my_pid < 0 || tl_my_pid >= (int)g_players.size())
        return -1;
    return g_players[tl_my_pid]->wakeup_pipe[0];
}

void mp_release_lock_for_io()
{
    if (!g_mp_initialized)
        return;
    if (tl_my_pid == 0)
    {
        if (g_mp_main_lock.owns_lock())
            g_mp_main_lock.unlock();
    }
    else
    {
        g_mp_mutex.unlock();
    }
}

void mp_reacquire_lock_after_io()
{
    if (!g_mp_initialized)
        return;
    if (tl_my_pid == 0)
    {
        if (!g_mp_main_lock.owns_lock())
            g_mp_main_lock.lock();
    }
    else
    {
        g_mp_mutex.lock();
    }
    _mp_switch_to(tl_my_pid);
}

void mp_drain_wakeup_and_redraw()
{
    if (!g_mp_initialized)
        return;
    MPPlayer& me = *g_players[tl_my_pid];
    _drain_wakeup(me);

    if (mp_is_guest_thread() && (!me.connected || g_mp_shutting_down))
        game_ended(game_exit::save);

    mp_check_pending_death();

    if (me.needs_redraw && me.in_dungeon && me.alive && crawl_state.game_started)
    {
        // Defer background dungeon redraws while the player is in zoomed-out
        // map view (X), a menu, popup, or other UI overlay so we never clobber
        // their active UI state (e.g. getting stuck in UI_VIEW_MAP).
        if ((tiles.get_ui_state() == UI_NORMAL || tiles.get_ui_state() == UI_INIT)
            && !ui::has_layout())
        {
            me.needs_redraw = false;
            flush_prev_message();
            los_changed();
            viewwindow();
            update_screen();
            tiles.set_need_redraw();
            tiles.redraw();
            tiles.flush_messages();
        }
    }
}

void mp_check_pending_death()
{
    if (!g_mp_initialized)
        return;
    MPPlayer& me = *g_players[tl_my_pid];
    if (me.pending_death && me.alive)
    {
        me.pending_death = false;
        kill_method_type cause = me.pending_death_cause;
        string src = me.pending_death_source;
        you.hp = 0;
        player_die(cause, MID_NOBODY, 0, nullptr, src.empty() ? nullptr : src.c_str());
    }
}

void mp_broadcast_message(const string& msg, int exclude_pid)
{
    if (!g_mp_initialized)
        return;

    for (auto& p : g_players)
    {
        if (p->id == exclude_pid || !p->in_dungeon || !p->alive || !p->connected)
            continue;
        MPContextGuard ctx(p->id);
        mprf(MSGCH_PLAIN, "%s", msg.c_str());
        flush_prev_message();
        p->needs_redraw = true;
        _signal_wakeup(*p);
    }
}

#endif // MULTIPLAYER
