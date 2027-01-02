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
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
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
#include "branch.h"
#include "chardump.h"
#include "cio.h"
#include "clua.h"
#include "coordit.h"
#include "delay.h"
#include "describe.h"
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
#include "syscalls.h"
#include "tags.h"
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
#include "version.h"
#include "view.h"
#include "viewgeom.h"

// Defined in main.cc
void world_reacts();

static void _mp_write_party_chronicle(bool finalized, bool saved_paused);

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
    // Fractional aut remainder (scaled by 2520) and per-viewer active-actor
    // tracking for monsters seen by N >= 2 players.
    map<mid_t, int> monster_aut_rem;
    map<mid_t, map<int, set<int>>> monster_other_actors;
    int level_turn_rem = 0;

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
    uint64_t connection_gen = 0;
    bool character_ready = false;
    bool in_dungeon = false;
    bool alive = true;
    bool escaped = false;
    bool waiting_for_turn = false;
    bool needs_redraw = false;
    bool deferred_force_more = false;

    // Pending death triggered while another player/monster was acting
    bool pending_death = false;
    kill_method_type pending_death_cause = KILLED_BY_MONSTER;
    string pending_death_source;
    string friendly_fire_by;

    // Chronicle / party roster metadata
    string start_species;
    string start_job;
    int end_xl = 0;
    int end_turns = 0;
    string end_place;
    string end_outcome;
    string end_killer;
    string morgue_file;

    // Shared XP earned by teammates, applied safely on this player's own thread
    // so level-up --more-- and stat-gain prompts never run on another thread!
    vector<pair<int, xp_tracking_type>> pending_shared_exp;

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
    mp_macro_ctx* p_macro = nullptr;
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
thread_local uint64_t tl_my_gen = 0;
thread_local int tl_mp_dlua_depth = 0;
int g_active_pid = 0;
bool g_mp_initialized = false;
bool g_mp_shutting_down = false;

// Active players & levels
vector<unique_ptr<MPPlayer>> g_players;
map<level_id, unique_ptr<MPActiveLevel>> g_levels;
package* g_shared_save = nullptr;

// Async-signal-safe host SIGHUP state (never relies on real_crawl_state,
// which may point to a guest thread's game_state when SIGHUP arrives).
static game_state* g_mp_host_crawl_state = nullptr;
static int g_mp_host_wakeup_write_fd = -1;
static volatile sig_atomic_t g_mp_seen_hups = 0;

// Party chronicle & structured party-log state (persisted across saves in
// optional chunk "mp_chron" inside g_shared_save).
struct MPPartyEvent
{
    int64_t ts = 0;
    string place;
    string player;
    int turn = 0;
    string text;
};

struct MPRosterRecord
{
    string name;
    bool is_host = false;
    string species;
    string job;
    int xl = 1;
    int turns = 0;
    string place;
    string outcome;
    string killer;
    string friendly_fire_by;
    string morgue_file;
};

static const size_t MP_MAX_CHRONICLE_EVENTS = 2000;
static const int MP_CHRONICLE_CHUNK_VERSION = 2;
int64_t g_mp_session_start = 0;
int64_t g_mp_last_chronicle_write = 0;
bool g_mp_had_multiplayer = false;
bool g_mp_chronicle_written = false;
string g_mp_chronicle_filename;
vector<MPPartyEvent> g_mp_party_events;
vector<MPRosterRecord> g_mp_past_roster;

static string _mp_json_escape(const string& s)
{
    string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s)
    {
        switch (c)
        {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
                out += make_stringf("\\u%04x", (unsigned)c);
            else
                out.push_back((char)c);
            break;
        }
    }
    return out;
}

static string _mp_format_utc_hms(int64_t ts)
{
    time_t t = (time_t)ts;
    struct tm gm;
    gmtime_r(&t, &gm);
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d", gm.tm_hour, gm.tm_min, gm.tm_sec);
    return buf;
}

static string _mp_format_utc_iso(int64_t ts)
{
    time_t t = (time_t)ts;
    struct tm gm;
    gmtime_r(&t, &gm);
    char buf[64];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d UTC",
             gm.tm_year + 1900, gm.tm_mon + 1, gm.tm_mday,
             gm.tm_hour, gm.tm_min, gm.tm_sec);
    return buf;
}

static string _mp_format_utc_file_ts(int64_t ts)
{
    time_t t = (time_t)ts;
    struct tm gm;
    gmtime_r(&t, &gm);
    char buf[64];
    snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d%02d%02d",
             gm.tm_year + 1900, gm.tm_mon + 1, gm.tm_mday,
             gm.tm_hour, gm.tm_min, gm.tm_sec);
    return buf;
}

static void _mp_append_chronicle_event(const string& player_name,
                                       const string& place,
                                       int turn,
                                       const string& text)
{
    if (text.empty() || g_mp_party_events.size() >= MP_MAX_CHRONICLE_EVENTS)
        return;
    if (g_mp_session_start == 0)
        g_mp_session_start = (int64_t)time(nullptr);
    MPPartyEvent ev;
    ev.ts = (int64_t)time(nullptr);
    ev.place = place.empty() ? "?" : place;
    ev.player = player_name.empty() ? "?" : player_name;
    ev.turn = turn;
    ev.text = text;
    // Replace newlines with spaces so chronicle table stays single-line per event
    for (char& ch : ev.text)
        if (ch == '\n' || ch == '\r')
            ch = ' ';
    g_mp_party_events.push_back(std::move(ev));
    if (g_mp_had_multiplayer && !g_mp_chronicle_written
        && (ev.ts - g_mp_last_chronicle_write) >= 5)
    {
        _mp_write_party_chronicle(false, false);
    }
}

static MPRosterRecord _mp_snapshot_roster_record(const MPPlayer& p)
{
    MPRosterRecord r;
    r.name = p.username;
    r.is_host = p.is_host;
    r.species = !p.start_species.empty() ? p.start_species
                : (p.p_you ? species::name(p.p_you->species) : "?");
    r.job = !p.start_job.empty() ? p.start_job
            : (p.p_you ? get_job_name(p.p_you->char_class) : "?");
    r.xl = p.end_xl > 0 ? p.end_xl : (p.p_you ? p.p_you->experience_level : 1);
    r.turns = p.end_turns > 0 ? p.end_turns : (p.p_you ? p.p_you->num_turns : 0);
    r.place = !p.end_place.empty() ? p.end_place
              : (p.current_level.is_valid() ? p.current_level.describe() : "D:1");
    if (!p.end_outcome.empty())
        r.outcome = p.end_outcome;
    else if (p.escaped)
        r.outcome = "escaped";
    else if (!p.alive)
        r.outcome = "died";
    else if (!p.connected)
        r.outcome = "disconnected";
    else
        r.outcome = "alive";
    r.killer = p.end_killer;
    r.friendly_fire_by = p.friendly_fire_by;
    r.morgue_file = p.morgue_file;
    return r;
}

static void _mp_save_chronicle_chunk(package* pkg)
{
    if (!pkg)
        return;
    try
    {
        writer outf(pkg, "mp_chron");
        marshallInt(outf, MP_CHRONICLE_CHUNK_VERSION);
        marshallInt(outf, g_mp_had_multiplayer ? 1 : 0);
        marshallInt(outf, (int)(g_mp_session_start >> 32));
        marshallInt(outf, (int)(g_mp_session_start & 0xffffffff));

        // Combine prior-session ended roster + any ended characters from this session
        vector<MPRosterRecord> ended = g_mp_past_roster;
        for (const auto& p : g_players)
        {
            if (p->character_ready && (!p->alive || p->escaped))
                ended.push_back(_mp_snapshot_roster_record(*p));
        }
        marshallInt(outf, (int)ended.size());
        for (const auto& r : ended)
        {
            marshallString(outf, r.name);
            marshallInt(outf, r.is_host ? 1 : 0);
            marshallString(outf, r.species);
            marshallString(outf, r.job);
            marshallInt(outf, r.xl);
            marshallInt(outf, r.turns);
            marshallString(outf, r.place);
            marshallString(outf, r.outcome);
            marshallString(outf, r.killer);
            marshallString(outf, r.friendly_fire_by);
            marshallString(outf, r.morgue_file);
        }

        marshallInt(outf, (int)g_mp_party_events.size());
        for (const auto& ev : g_mp_party_events)
        {
            marshallInt(outf, (int)(ev.ts >> 32));
            marshallInt(outf, (int)(ev.ts & 0xffffffff));
            marshallString(outf, ev.place);
            marshallString(outf, ev.player);
            marshallInt(outf, ev.turn);
            marshallString(outf, ev.text);
        }
        marshallString(outf, g_mp_chronicle_filename);
    }
    catch (...) {}
}

static void _mp_load_chronicle_chunk(package* pkg)
{
    if (!pkg || !pkg->has_chunk("mp_chron"))
        return;
    try
    {
        reader inf(pkg, "mp_chron");
        const int ver = unmarshallInt(inf);
        if (ver != 1 && ver != MP_CHRONICLE_CHUNK_VERSION)
            return;
        g_mp_had_multiplayer = (unmarshallInt(inf) != 0);
        const uint64_t hi = (uint32_t)unmarshallInt(inf);
        const uint64_t lo = (uint32_t)unmarshallInt(inf);
        g_mp_session_start = (int64_t)((hi << 32) | lo);

        g_mp_past_roster.clear();
        const int nroster = unmarshallInt(inf);
        for (int i = 0; i < nroster && i < 256; ++i)
        {
            MPRosterRecord r;
            r.name = unmarshallString(inf);
            r.is_host = (unmarshallInt(inf) != 0);
            r.species = unmarshallString(inf);
            r.job = unmarshallString(inf);
            r.xl = unmarshallInt(inf);
            r.turns = unmarshallInt(inf);
            r.place = unmarshallString(inf);
            r.outcome = unmarshallString(inf);
            r.killer = unmarshallString(inf);
            r.friendly_fire_by = unmarshallString(inf);
            r.morgue_file = unmarshallString(inf);
            g_mp_past_roster.push_back(std::move(r));
        }

        g_mp_party_events.clear();
        const int nevs = unmarshallInt(inf);
        for (int i = 0; i < nevs && i < (int)MP_MAX_CHRONICLE_EVENTS; ++i)
        {
            MPPartyEvent ev;
            const uint64_t ehi = (uint32_t)unmarshallInt(inf);
            const uint64_t elo = (uint32_t)unmarshallInt(inf);
            ev.ts = (int64_t)((ehi << 32) | elo);
            ev.place = unmarshallString(inf);
            ev.player = unmarshallString(inf);
            ev.turn = unmarshallInt(inf);
            ev.text = unmarshallString(inf);
            g_mp_party_events.push_back(std::move(ev));
        }
        if (ver >= 2)
            g_mp_chronicle_filename = unmarshallString(inf);
    }
    catch (...) {}
}

static void _mp_block_process_signals()
{
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGQUIT);
    sigaddset(&mask, SIGWINCH);
    pthread_sigmask(SIG_BLOCK, &mask, nullptr);
}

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

static monster* _find_avatar_in_env(crawl_environment& e, int pid)
{
    for (int i = 0; i < MAX_MONSTERS; ++i)
    {
        monster& m = e.mons[i];
        if (m.alive() && m.props.exists(MP_PLAYER_ID_KEY)
            && m.props[MP_PLAYER_ID_KEY].get_int() == pid)
        {
            return &m;
        }
    }
    return nullptr;
}

static void _remove_avatar_from_env(crawl_environment& e, int pid,
                                    coord_def* out_synced_pos = nullptr)
{
    unwind_var<crawl_environment*> env_guard(real_env, &e);
    monster* m = _find_avatar_in_env(e, pid);
    if (!m)
        return;

    const int idx = (int)(m - e.mons.buffer());
    const coord_def mpos = m->pos();
    if (out_synced_pos && in_bounds(mpos))
        *out_synced_pos = mpos;

    if (in_bounds(mpos) && e.mgrid(mpos) == idx)
        e.mgrid(mpos) = NON_MONSTER;
    m->reset();
}

static coord_def _find_open_spawn_pos(crawl_environment& e, const coord_def& pref)
{
    auto is_ok = [&](const coord_def& c) -> bool {
        if (!in_bounds(c))
            return false;
        if (e.mgrid(c) != NON_MONSTER)
            return false;
        const dungeon_feature_type feat = e.grid(c);
        return !feat_is_solid(feat) && !feat_is_lava(feat)
               && feat != DNGN_DEEP_WATER && feat != DNGN_TRAP_SHAFT;
    };

    if (in_bounds(pref) && is_ok(pref))
        return pref;

    for (int rad = 1; rad <= 10; ++rad)
    {
        for (int dy = -rad; dy <= rad; ++dy)
            for (int dx = -rad; dx <= rad; ++dx)
            {
                if (max(abs(dx), abs(dy)) != rad)
                    continue;
                coord_def c = pref + coord_def(dx, dy);
                if (is_ok(c))
                    return c;
            }
    }

    for (rectangle_iterator ri(1); ri; ++ri)
        if (is_ok(*ri))
            return *ri;

    return pref;
}

static void _populate_avatar_from_player(monster& m, const MPPlayer& p)
{
    const player& pl = *p.p_you;
    m.type = MONS_PLAYER_ILLUSION;
    m.base_monster = MONS_NO_MONSTER;
    m.mname = pl.your_name.empty() ? p.username : pl.your_name;
    m.base_attitude = ATT_FRIENDLY;
    m.behaviour = BEH_WANDER;
    m.foe = MHITNOT;
    m.set_hit_dice(max(1, pl.experience_level));
    m.max_hit_points = max(1, pl.hp_max);
    m.hit_points = max(1, pl.hp);
    m.speed = 10;
    m.speed_increment = 70;
    m.colour = LIGHTCYAN;
    m.flags |= MF_NO_REWARD | MF_NAME_REPLACE | MF_NO_REGEN;
    m.props[MP_PLAYER_ID_KEY] = p.id;

    if (!m.ghost)
        m.ghost.reset(new ghost_demon());
    ghost_demon& g = *m.ghost;
    g.name = m.mname;
    g.species = pl.species;
    g.job = pl.char_class;
    g.religion = pl.religion;
    g.xl = pl.experience_level;
    g.max_hp = max(1, pl.hp_max);
    g.ac = max(0, pl.armour_class_scaled(1));
    g.ev = max(0, pl.evasion_scaled(1));
    g.willpower = max(10, pl.willpower());
    g.damage = 5;
    g.speed = 10;
    g.move_energy = 10;
    g.see_invis = pl.can_see_invisible();
    g.flies = pl.airborne();
    g.colour = LIGHTCYAN;
}

static int _place_or_sync_avatar(crawl_environment& e, MPPlayer& p)
{
    if (!p.in_dungeon || !p.alive || !p.connected || p.escaped || !p.p_you)
        return NON_MONSTER;

    coord_def pos = p.p_you->pos();
    if (!in_bounds(pos))
        return NON_MONSTER;

    // Ensure monster::mindex(), reset(), set_new_monster_id(), and mid_cache
    // operate on `e` even when real_env points to another floor or excursion_env!
    unwind_var<crawl_environment*> env_guard(real_env, &e);

    monster* m = _find_avatar_in_env(e, p.id);
    if (!m)
    {
        // Find a free monster slot directly in `e`
        int free_idx = -1;
        for (int i = 0; i < MAX_MONSTERS; ++i)
        {
            if (e.mons[i].type == MONS_NO_MONSTER)
            {
                free_idx = i;
                break;
            }
        }
        if (free_idx < 0)
            return NON_MONSTER;

        m = &e.mons[free_idx];
        m->reset();
        if (p.avatar_mid == 0)
        {
            m->set_new_monster_id();
            p.avatar_mid = m->mid;
        }
        else
        {
            m->mid = p.avatar_mid;
            e.mid_cache[m->mid] = free_idx;
        }
        if (free_idx >= e.max_mon_index)
            e.max_mon_index = free_idx + 1;
    }
    else
    {
        const int old_idx = (int)(m - e.mons.buffer());
        if (in_bounds(m->pos()) && e.mgrid(m->pos()) == old_idx)
            e.mgrid(m->pos()) = NON_MONSTER;
    }

    // Make sure target cell isn't occupied by another monster
    if (e.mgrid(pos) != NON_MONSTER)
    {
        pos = _find_open_spawn_pos(e, pos);
        p.p_you->position = pos;
    }

    const int idx = (int)(m - e.mons.buffer());
    ASSERT(idx >= 0 && idx < MAX_MONSTERS);
    _populate_avatar_from_player(*m, p);
    m->set_position(pos);
    e.mgrid(pos) = idx;
    return idx;
}

static void _remap_foes_on_switch(crawl_environment& e,
                                  int old_avatar_idx, int cur_avatar_idx)
{
    for (int i = 0; i < MAX_MONSTERS; ++i)
    {
        monster& m = e.mons[i];
        if (!m.alive() || m.props.exists(MP_PLAYER_ID_KEY))
            continue;
        if (m.foe == MHITYOU)
        {
            if (old_avatar_idx != NON_MONSTER)
                m.foe = old_avatar_idx;
            else
                m.foe = MHITNOT;
        }
        else if (cur_avatar_idx != NON_MONSTER && m.foe == cur_avatar_idx)
        {
            m.foe = MHITYOU;
        }
    }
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

    int old_avatar_idx = NON_MONSTER;
    const bool same_level = (old.in_dungeon && cur.in_dungeon
                             && !old.in_excursion && !cur.in_excursion
                             && old.current_level == cur.current_level);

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
            if (old.alive && old.connected && !old.escaped)
                old_avatar_idx = _place_or_sync_avatar(*old_lvl.lvl_env, old);
            else
                _remove_avatar_from_env(*old_lvl.lvl_env, old.id);

            if (!same_level)
                _remap_foes_on_switch(*old_lvl.lvl_env, old_avatar_idx, NON_MONSTER);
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
    mp_set_macro_ctx(cur.p_macro);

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

            // Remove cur's own avatar (syncing any swap/push position back!)
            coord_def synced_pos;
            monster* cur_av = _find_avatar_in_env(*cur_lvl.lvl_env, cur.id);
            int cur_avatar_idx = cur_av ? cur_av->mindex() : NON_MONSTER;
            if (cur_av)
            {
                _remove_avatar_from_env(*cur_lvl.lvl_env, cur.id, &synced_pos);
                if (in_bounds(synced_pos))
                {
                    // Clear stale avatar ghost from shared map_knowledge at cur's tile
                    cur_lvl.lvl_env->map_knowledge(synced_pos).clear_monster();
                    if (cur.p_you->pos() != synced_pos)
                        cur.p_you->position = synced_pos;
                }
            }

            // Remap monster foes so monsters keep targeting the right player!
            _remap_foes_on_switch(*cur_lvl.lvl_env,
                                  same_level ? old_avatar_idx : NON_MONSTER,
                                  cur_avatar_idx);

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
    invalidate_agrid(true);
}

class MPContextGuard
{
public:
    explicit MPContextGuard(int target_pid)
        : prev_pid(g_active_pid), prev_show_more(true), changed_more(false)
    {
        if (target_pid != prev_pid)
            _mp_switch_to(target_pid);
        if (g_active_pid != tl_my_pid && real_crawl_state)
        {
            prev_show_more = crawl_state.show_more_prompt;
            crawl_state.show_more_prompt = false;
            changed_more = true;
        }
    }
    ~MPContextGuard()
    {
        if (changed_more && real_crawl_state)
            crawl_state.show_more_prompt = prev_show_more;
        if (g_active_pid != prev_pid)
            _mp_switch_to(prev_pid);
    }
private:
    int prev_pid;
    bool prev_show_more;
    bool changed_more;
};

static vector<int> _active_players_on_level(const MPActiveLevel& lvl)
{
    vector<int> res;
    for (int pid : lvl.players_present)
    {
        const MPPlayer& p = *g_players[pid];
        if (p.in_dungeon && p.alive && p.connected && !p.escaped && !p.pending_death)
            res.push_back(pid);
    }
    return res;
}

static bool _players_share_sight_or_monster(const MPActiveLevel& lvl,
                                            int pid_a, int pid_b)
{
    const coord_def pos_a = g_players[pid_a]->p_you->pos();
    const coord_def pos_b = g_players[pid_b]->p_you->pos();
    if (!in_bounds(pos_a) || !in_bounds(pos_b))
        return false;

    // Direct LOS between players
    if (cell_see_cell(pos_a, pos_b, LOS_DEFAULT))
        return true;

    // Extended sight: both players can see the same living non-avatar monster
    const crawl_environment& e = *lvl.lvl_env;
    for (int i = 0; i < MAX_MONSTERS; ++i)
    {
        const monster& m = e.mons[i];
        if (!m.alive() || m.props.exists(MP_PLAYER_ID_KEY))
            continue;
        if (!in_bounds(m.pos()))
            continue;
        if (cell_see_cell(pos_a, m.pos(), LOS_DEFAULT)
            && cell_see_cell(pos_b, m.pos(), LOS_DEFAULT))
        {
            return true;
        }
    }
    return false;
}

static set<int> _compute_coupled_component(const MPActiveLevel& lvl, int start_pid)
{
    set<int> comp;
    comp.insert(start_pid);

    const vector<int> active = _active_players_on_level(lvl);
    if (active.size() <= 1)
        return comp;

    // Ensure globallos and real_env point at lvl for cell_see_cell
    crawl_environment* saved_env = real_env;
    mp_globallos_ctx* saved_glos = mp_get_globallos();
    real_env = lvl.lvl_env.get();
    mp_set_globallos(lvl.globallos);

    queue<int> q;
    q.push(start_pid);
    while (!q.empty())
    {
        int u = q.front();
        q.pop();
        for (int v : active)
        {
            if (comp.count(v))
                continue;
            if (_players_share_sight_or_monster(lvl, u, v))
            {
                comp.insert(v);
                q.push(v);
            }
        }
    }

    real_env = saved_env;
    mp_set_globallos(saved_glos);
    return comp;
}

static void _wake_players(const set<int>& pids, bool request_redraw, int exclude_pid = -1)
{
    for (int pid : pids)
    {
        if (pid == exclude_pid)
            continue;
        MPPlayer& p = *g_players[pid];
        if (request_redraw)
            p.needs_redraw = true;
        _signal_wakeup(p);
    }
    g_mp_cv.notify_all();
}

static void _clear_player_monster_credits(MPActiveLevel& lvl, int pid)
{
    lvl.monster_aut_rem.clear();
    for (auto& kv : lvl.monster_other_actors)
    {
        kv.second.erase(pid);
        for (auto& pkv : kv.second)
            pkv.second.erase(pid);
    }
}

static string _guest_save_prefix(const string& username)
{
    return "mp_g_" + lowercase_string(username) + "_";
}

static void _mp_repair_broken_scrolls_in_inv()
{
    for (item_def& item : you.inv)
    {
        if (!item.defined() || item.base_type != OBJ_SCROLLS)
            continue;
        if (item.sub_type >= 0 && item.sub_type < NUM_SCROLLS
            && (item.subtype_rnd >> 16) != OBJ_SCROLLS)
        {
            item.subtype_rnd = you.item_description[IDESC_SCROLLS][item.sub_type];
        }
    }
}

static void _mp_repair_broken_scrolls_on_level()
{
    for (item_def& item : env.item)
    {
        if (!item.defined() || item.base_type != OBJ_SCROLLS)
            continue;
        if (item.sub_type >= 0 && item.sub_type < NUM_SCROLLS
            && (item.subtype_rnd >> 16) != OBJ_SCROLLS)
        {
            item.subtype_rnd = you.item_description[IDESC_SCROLLS][item.sub_type];
        }
    }
}

static void _sync_shared_state_to_new_player()
{
    unwind_bool guard(g_in_share_sync, true);
    // Share host's randomized unidentified item appearances (scroll labels,
    // potion colors, wands, rings, staves) and orb guardian with all guests!
    if (!g_players.empty() && g_players[0]->p_you && g_players[0]->p_you != &you)
    {
        you.item_description = g_players[0]->p_you->item_description;
        you.zot_orb_monster = g_players[0]->p_you->zot_orb_monster;
        _mp_repair_broken_scrolls_in_inv();
    }
    if (g_shared_gold > 0)
        you.gold = g_shared_gold;
    for (int r = 0; r < NUM_RUNE_TYPES; ++r)
        if (g_shared_runes[r])
            you.runes.set(r);
    if (!you.has_mutation(MUT_INNATE_CASTER))
    {
        for (int s = 0; s < NUM_SPELLS; ++s)
            if (g_shared_spells[s])
                you.spell_library.set(s, true);
    }
    if (g_shared_orb)
        you.chapter = CHAPTER_ESCAPING;
    for (const level_id& lid : g_shared_visited_levels)
        you.set_level_visited(lid);
    mp_sync_worldgen_before_builder();
}

static void _guest_thread_main(int pid, uint64_t my_gen)
{
    _mp_block_process_signals();
    tl_my_pid = pid;
    tl_my_gen = my_gen;

    std::unique_lock<std::mutex> lock(g_mp_mutex);
    try
    {
    _mp_switch_to(pid);

    MPPlayer& me = *g_players[pid];

    // Bind and wait for WebTiles server to attach to guest's Unix socket.
    tiles.m_sock_name = me.socket_path;
    tiles.m_await_connection = true;

    // Wait for attach without holding the giant lock inside _await_connection
    // (tileweb.cc calls mp_release_lock_for_io / mp_reacquire_lock_after_io!)
    if (!tiles.initialise())
    {
        me.alive = false;
        if (me.connection_gen == my_gen)
            me.connected = false;
        return;
    }

    crawl_state.io_inited = true;
    crawl_state.type = GAME_TYPE_NORMAL;
    crawl_state.show_more_prompt = true;
    clua.init_libraries();
    {
        // Load Lua builtins (clua/autofight.lua, automagic.lua, stash.lua,
        // delays.lua, kills.lua), default options, and the guest's own rcfile
        // and macro file (never falling back to or overwriting the host's!).
        string guest_rc;
        if (!SysEnv.crawl_rc.empty())
        {
            const string dir = get_parent_directory(SysEnv.crawl_rc);
            guest_rc = catpath(dir, me.username + ".rc");
        }
        string guest_macro_dir;
        if (!SysEnv.macro_dir.empty())
        {
            const string mdir = get_parent_directory(SysEnv.macro_dir);
            guest_macro_dir = catpath(mdir, me.username + ".macro");
        }
        else if (!SysEnv.crawl_rc.empty())
        {
            const string dir = get_parent_directory(SysEnv.crawl_rc);
            guest_macro_dir = catpath(dir, me.username + ".macro");
        }
        string guest_morgue_dir;
        if (!SysEnv.morgue_dir.empty())
        {
            string m = SysEnv.morgue_dir;
            while (m.size() > 1 && m.back() == FILE_SEPARATOR)
                m.pop_back();
            const string base = get_parent_directory(m);
            guest_morgue_dir = catpath(base, me.username);
        }
        else if (!SysEnv.crawl_rc.empty())
        {
            const string dir = get_parent_directory(SysEnv.crawl_rc);
            guest_morgue_dir = catpath(dir, me.username);
        }
        unwind_var<string> rc_guard(SysEnv.crawl_rc,
                                    (!guest_rc.empty() && file_exists(guest_rc))
                                        ? guest_rc : "");
        unwind_var<string> macro_guard(SysEnv.macro_dir, guest_macro_dir);
        unwind_var<string> morgue_guard(SysEnv.morgue_dir, guest_morgue_dir);
        init_keybindings();
        read_init_file(true);
        Options.fixup_options();
        if (!guest_macro_dir.empty())
            Options.macro_dir = guest_macro_dir;
        if (!guest_morgue_dir.empty())
        {
            Options.morgue_dir = guest_morgue_dir;
            string mk = guest_morgue_dir;
            check_mkdir("Morgue directory", &mk, true);
        }
        Options.game.name = me.username;
        Options.no_save = true;
        macro_init();
    }
    crawl_view.init_geometry();
    tiles.resize();

    // Let guest choose their character species/background/weapon normally,
    // OR automatically restore their saved co-op character from the host's save!
    newgame_def choice = Options.game;
    choice.type = GAME_TYPE_NORMAL;
    choice.name = me.username;
    newgame_def defaults;
    defaults.type = GAME_TYPE_NORMAL;
    defaults.name = me.username;
    newgame_def ng;

    bool ok_game = false;
    bool restored_guest = false;
    const string guest_prefix = _guest_save_prefix(me.username);
    try
    {
        // Wait until dungeon & shared save exist (host entered dungeon, OR
        // host already died/re-rolled while guests are playing!)
        while (!g_shared_save && !g_mp_shutting_down && me.connected)
        {
            g_mp_cv.wait(lock);
            _mp_switch_to(pid);
        }
        if (g_mp_shutting_down || !me.connected)
        {
            me.alive = false;
            tiles.shutdown();
            return;
        }

        if (g_shared_save && g_shared_save->has_chunk(guest_prefix + "you"))
        {
            clear_message_store();
            restored_guest = mp_load_guest_from_package(g_shared_save, guest_prefix);
            ok_game = restored_guest;
        }

        if (!restored_guest)
        {
            // choose_game returns true only if loading an existing save; false means
            // ng is populated with the player's new character choices.
            choose_game(ng, choice, defaults);
            ng.type = GAME_TYPE_NORMAL;
            ng.name = me.username;
            ok_game = true;
        }
    }
    catch (const game_ended_condition&)
    {
        ok_game = false;
    }
    catch (...)
    {
        ok_game = false;
    }

    if (!ok_game || g_mp_shutting_down || !me.connected)
    {
        me.alive = false;
        me.connected = false;
        tiles.send_exit_reason("cancel");
        tiles.shutdown();
        return;
    }

    coord_def saved_pos(-1, -1);
    level_id spawn_lvl(BRANCH_DUNGEON, 1);

    if (restored_guest)
    {
        you.your_name = me.username;
        you.save = g_shared_save;
        you.game_seed = g_players[0]->p_you->game_seed;
        saved_pos = you.pos();
        level_id saved_lvl(you.where_are_you, you.depth);
        if (saved_lvl.is_valid()
            && (g_levels.count(saved_lvl)
                || (g_shared_save && g_shared_save->has_chunk(saved_lvl.describe()))))
        {
            spawn_lvl = saved_lvl;
        }
        else
        {
            you.where_are_you = BRANCH_DUNGEON;
            you.depth = 1;
            saved_pos.reset();
        }
    }
    else
    {
        // Set up guest character stats, skills, items, spells (without regenerating dungeon!)
        clear_message_store();
        setup_game(ng, false);
        you.your_name = me.username;
        you.save = g_shared_save;
        you.where_are_you = BRANCH_DUNGEON;
        you.depth = 1;
        you.game_seed = g_players[0]->p_you->game_seed;
    }

    init_player_doll();
    me.player_doll_base = player_doll;
    me.equipped_doll = player_doll;
    fill_doll_equipment(me.equipped_doll);
    me.has_equipped_doll = true;
    shopping_list.refresh();
    // Collect guest's own starting spells BEFORE merging host's shared library
    // so starting spells are shared symmetrically in both directions!
    vector<spell_type> guest_start_spells;
    if (!restored_guest && !you.has_mutation(MUT_INNATE_CASTER))
    {
        for (int s = 0; s < NUM_SPELLS; ++s)
            if (you.spell_library[s])
                guest_start_spells.push_back(static_cast<spell_type>(s));
    }
    _sync_shared_state_to_new_player();
    if (!guest_start_spells.empty())
        mp_share_spells(guest_start_spells);

    // Spawn or restore guest onto spawn_lvl
    me.character_ready = (you.hp > 0);
    if (!me.character_ready)
    {
        me.alive = false;
        me.connected = false;
        tiles.send_exit_reason("cancel");
        tiles.shutdown();
        return;
    }
    me.current_level = spawn_lvl;
    me.in_dungeon = true;
    me.start_species = species::name(you.species);
    me.start_job = get_job_name(you.char_class);
    g_mp_had_multiplayer = true;
    g_mp_chronicle_written = false;
    _mp_append_chronicle_event(
        me.username, spawn_lvl.describe(), you.num_turns,
        make_stringf(restored_guest ? "Rejoined the party as a %s %s (XL %d)."
                                    : "Joined the party as a %s %s.",
                     me.start_species.c_str(), me.start_job.c_str(),
                     you.experience_level));
    _mp_write_party_chronicle(false, false);
    crawl_state.game_started = true;
    crawl_state.need_save = true;

    bool already_loaded = mp_before_load_level(
        level_id(), spawn_lvl, restored_guest ? LOAD_RESTART_GAME : LOAD_START_GAME);
    if (!already_loaded)
    {
        // Level was saved to disk (e.g. host is on a different floor); restore from shared save!
        load_level(DNGN_STONE_STAIRS_UP_I,
                   restored_guest ? LOAD_RESTART_GAME : LOAD_START_GAME,
                   level_id());
    }
    else
    {
        you.on_current_level = true;
        you.set_level_visited(spawn_lvl);
        if (!restored_guest)
        {
            PlaceInfo delta;
            delta.num_visits = 1;
            delta.levels_seen = 1;
            you.global_info += delta;
            you.get_place_info() += delta;
        }
        // Sync avatars of all OTHER players on this level into env
        MPActiveLevel& slvl = *g_levels[spawn_lvl];
        for (int opid : slvl.players_present)
            if (opid != pid)
                _place_or_sync_avatar(*slvl.lvl_env, *g_players[opid]);
    }

    // Choose spawn tile: restored position if valid, else D:1 exit stairs (or nearest open cell)
    coord_def start_pos(GXM / 2, GYM / 2);
    if (restored_guest && in_bounds(saved_pos))
    {
        start_pos = saved_pos;
    }
    else if (in_bounds(you.pos()) && !already_loaded)
    {
        start_pos = you.pos();
    }
    else
    {
        for (rectangle_iterator ri(1); ri; ++ri)
        {
            if (env.grid(*ri) == DNGN_EXIT_DUNGEON)
            {
                start_pos = *ri;
                break;
            }
        }
    }
    // Avoid overlapping host or any other player/monster
    const coord_def host_pos = (g_players[0]->in_dungeon && g_players[0]->current_level == spawn_lvl)
                               ? g_players[0]->p_you->pos()
                               : coord_def(-1, -1);
    auto cell_free = [&](const coord_def& c) -> bool {
        if (!in_bounds(c) || c == host_pos)
            return false;
        if (env.mgrid(c) != NON_MONSTER)
            return false;
        const dungeon_feature_type f = env.grid(c);
        return !feat_is_solid(f) && !feat_is_lava(f) && f != DNGN_DEEP_WATER;
    };
    if (!cell_free(start_pos))
    {
        bool found = false;
        for (int rad = 1; rad <= 10 && !found; ++rad)
            for (int dy = -rad; dy <= rad && !found; ++dy)
                for (int dx = -rad; dx <= rad && !found; ++dx)
                {
                    coord_def c = start_pos + coord_def(dx, dy);
                    if (cell_free(c))
                    {
                        start_pos = c;
                        found = true;
                    }
                }
    }

    you.position = start_pos;
    you.on_current_level = true;
    crawl_state.game_started = true;
    crawl_state.need_save = true;

    // Immediately checkpoint guest so they survive disconnects/crashes from turn 0
    mp_save_this_guest(true);

    MPActiveLevel& spawn_active_lvl = *g_levels[spawn_lvl];
    los_changed();
    crawl_view.set_player_at(you.pos(), true);

    if (restored_guest)
    {
        mprf(MSGCH_PLAIN, "<yellow>Welcome back to multiplayer DCSS, %s the %s %s!</yellow>",
             you.your_name.c_str(),
             species::name(you.species).c_str(),
             get_job_name(you.char_class));
    }
    else
    {
        mprf(MSGCH_PLAIN, "<yellow>Welcome to multiplayer DCSS, %s the %s %s!</yellow>",
             you.your_name.c_str(),
             species::name(you.species).c_str(),
             get_job_name(you.char_class));
    }
    flush_prev_message();
    tiles.set_ui_state(UI_NORMAL);
    viewwindow();
    update_screen();
    tiles.redraw();
    tiles.flush_messages();

    if (restored_guest)
    {
        mp_broadcast_message(make_stringf("<lightcyan>%s (%s %s) has rejoined on %s!</lightcyan>",
                                          you.your_name.c_str(),
                                          species::get_abbrev(you.species),
                                          get_job_abbrev(you.char_class),
                                          spawn_lvl.describe().c_str()),
                             pid);
    }
    else
    {
        mp_broadcast_message(make_stringf("<lightcyan>%s (%s %s) has joined the dungeon on %s!</lightcyan>",
                                          you.your_name.c_str(),
                                          species::get_abbrev(you.species),
                                          get_job_abbrev(you.char_class),
                                          spawn_lvl.describe().c_str()),
                             pid);
    }

    // Wake players on spawn_lvl so they immediately see the newly arrived teammate!
    _wake_players(spawn_active_lvl.players_present, true);

    try
    {
        mp_run_guest_game_loop();
    }
    catch (const game_ended_condition& ge)
    {
        if (ge.exit_reason == game_exit::win || ge.exit_reason == game_exit::leave)
            me.escaped = true;
        else if (ge.exit_reason == game_exit::death || ge.exit_reason == game_exit::quit)
            me.alive = false;
        if (me.connection_gen == my_gen)
            me.connected = false;
    }
    catch (...)
    {
        if (me.connection_gen == my_gen)
            me.connected = false;
    }

    // Cleanly exit immediately if host is shutting down (host already saved us!)
    _mp_switch_to(pid);
    if (me.pending_death || you.hp <= 0)
        me.alive = false;
    if (g_mp_shutting_down)
    {
        me.in_dungeon = false;
        tiles.send_exit_reason("saved", "Host saved and quit the co-op game. Your character was saved.");
        tiles.flush_messages();
        tiles.shutdown();
        return;
    }

    // Save living guest character before detaching from level!
    if (me.alive && !me.escaped && g_shared_save)
        mp_save_this_guest(false);

    auto lit = g_levels.find(me.current_level);
    if (lit != g_levels.end())
    {
        MPActiveLevel& lvl = *lit->second;
        const bool was_last_on_level =
            lvl.players_present.empty()
            || (lvl.players_present.size() == 1
                && lvl.players_present.count(pid) == 1);
        if (was_last_on_level && g_shared_save)
        {
            // Persist this floor before evicting it from memory (delete_files()
            // clears you.save and crawl_state.need_save on death/escape).
            unwind_var<package*> save_guard(you.save, g_shared_save);
            unwind_bool need_save_guard(crawl_state.need_save, true);
            save_level(me.current_level);
        }
        if (lvl.view_owner_pid == pid)
        {
            _get_level_view(me, me.current_level)
                .swap_out(*lvl.lvl_env);
            lvl.view_owner_pid = -1;
        }
        lvl.players_present.erase(pid);
        _clear_player_monster_credits(lvl, pid);
        _remove_avatar_from_env(*lvl.lvl_env, pid);
        if (lvl.players_present.empty())
            g_levels.erase(lit);
        else
            _wake_players(lvl.players_present, true, pid);
    }
    if (g_shared_save && !g_mp_shutting_down)
        g_shared_save->commit();
    me.in_dungeon = false;
    tiles.flush_messages();
    tiles.shutdown();
    _signal_wakeup(*g_players[0]);
    g_mp_cv.notify_all();
    }
    catch (...)
    {
        if (pid >= 0 && pid < (int)g_players.size())
        {
            MPPlayer& me = *g_players[pid];
            if (me.connection_gen == my_gen)
                me.connected = false;
            me.in_dungeon = false;
            if (g_active_pid == pid)
                tiles.shutdown();
        }
        g_mp_cv.notify_all();
    }
}

} // anonymous namespace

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
    host->character_ready = true;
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
    host->p_macro = mp_get_macro_ctx();
    host->p_tiles = make_unique<TilesFramework>(); // holds inactive slot when switched away
    host->scratch_env = make_unique<crawl_environment>();
    host->scratch_env->level_map_ids.init(INVALID_MAP_INDEX);
    host->scratch_tile_env = make_unique<crawl_tile_environment>();
    host->scratch_dungeon_events = make_unique<dgn_event_dispatcher>();
    host->scratch_globallos = mp_create_globallos();
    _init_wakeup_pipe(*host);
    tiles.m_wakeup_fd = host->wakeup_pipe[0];
    g_mp_host_crawl_state = real_crawl_state;
    g_mp_host_wakeup_write_fd = host->wakeup_pipe[1];
    g_mp_seen_hups = 0;

    g_players.push_back(std::move(host));
    g_mp_main_lock.lock();
    g_mp_initialized = true;
}

bool mp_mark_host_hangup()
{
    if (!g_mp_initialized || !g_mp_host_crawl_state)
        return false;
    g_mp_seen_hups = 1;
    g_mp_host_crawl_state->seen_hups++;
    if (g_mp_host_wakeup_write_fd >= 0)
    {
        const char b = 1;
        const ssize_t r = write(g_mp_host_wakeup_write_fd, &b, 1);
        UNUSED(r);
    }
    return true;
}

bool mp_host_seen_hups()
{
    return g_mp_seen_hups != 0;
}

void mp_host_entered_dungeon()
{
    if (!g_mp_initialized)
        return;

    MPPlayer& host = *g_players[0];
    host.username = you.your_name;
    host.in_dungeon = true;
    host.current_level = level_id::current();
    host.start_species = species::name(you.species);
    host.start_job = get_job_name(you.char_class);
    host.player_doll_base = player_doll;
    host.equipped_doll = player_doll;
    fill_doll_equipment(host.equipped_doll);
    host.has_equipped_doll = true;
    g_shared_save = you.save;
    if (g_mp_session_start == 0)
        g_mp_session_start = (int64_t)time(nullptr);
    _mp_load_chronicle_chunk(g_shared_save);
    if (g_mp_party_events.empty())
    {
        _mp_append_chronicle_event(
            host.username, host.current_level.describe(), you.num_turns,
            make_stringf("Began the quest for the Orb as a %s %s.",
                         host.start_species.c_str(), host.start_job.c_str()));
    }
    else if (g_mp_had_multiplayer)
    {
        _mp_write_party_chronicle(false, false);
    }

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

bool mp_in_foreign_context()
{
    return g_mp_initialized && g_active_pid != tl_my_pid;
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

void mp_dlua_enter()
{
    ++tl_mp_dlua_depth;
}

void mp_dlua_exit()
{
    if (tl_mp_dlua_depth > 0)
        --tl_mp_dlua_depth;
}

bool mp_in_dlua()
{
    return tl_mp_dlua_depth > 0;
}

bool mp_in_non_yieldable_section()
{
    return g_mp_initialized && (tl_mp_dlua_depth > 0 || you.entering_level);
}

void mp_defer_more(bool user_forced)
{
    if (!g_mp_initialized || !user_forced)
        return;
    if (tl_my_pid < 0 || tl_my_pid >= (int)g_players.size())
        return;
    g_players[tl_my_pid]->deferred_force_more = true;
}

void mp_flush_deferred_more()
{
    if (!g_mp_initialized || mp_in_foreign_context() || mp_in_non_yieldable_section())
        return;
    if (tl_my_pid < 0 || tl_my_pid >= (int)g_players.size())
        return;
    MPPlayer& me = *g_players[tl_my_pid];
    if (!me.deferred_force_more)
        return;
    me.deferred_force_more = false;
    if (me.alive && !me.escaped && !crawl_state.game_crashed && !crawl_state.seen_hups)
        more(true);
}

void mp_release_lock_for_io()
{
    if (!g_mp_initialized || tl_mp_dlua_depth > 0)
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
    if (!g_mp_initialized || tl_mp_dlua_depth > 0)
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

static void _apply_pending_shared_exp(MPPlayer& me)
{
    if (me.pending_shared_exp.empty() || !me.in_dungeon || !me.alive
        || me.escaped || !crawl_state.game_started)
    {
        return;
    }

    auto pending = std::move(me.pending_shared_exp);
    me.pending_shared_exp.clear();

    unwind_bool guard(g_in_share_sync, true);
    for (const auto& entry : pending)
    {
        const int experience = entry.first;
        const xp_tracking_type xp_tracking = entry.second;
        if (experience <= 0)
            continue;
        const unsigned int exp_gain = gain_exp(experience);
        PlaceInfo delta;
        delta.mon_kill_exp += exp_gain;
        you.global_info += delta;
        you.get_place_info() += delta;
        LevelXPInfo xp_delta;
        if (xp_tracking == XP_NON_VAULT)
            xp_delta.non_vault_xp += exp_gain;
        else if (xp_tracking == XP_VAULT)
            xp_delta.vault_xp += exp_gain;
        you.global_xp_info += xp_delta;
        you.get_level_xp_info() += xp_delta;
    }
    me.needs_redraw = true;
}

bool mp_should_abort_io()
{
    if (!g_mp_initialized)
        return false;
    if (g_mp_shutting_down)
        return true;
    if (mp_is_guest_thread())
    {
        const MPPlayer& me = *g_players[tl_my_pid];
        if (!me.connected || me.connection_gen != tl_my_gen)
            return true;
    }
    return false;
}

void mp_drain_wakeup_and_redraw()
{
    if (!g_mp_initialized)
        return;
    MPPlayer& me = *g_players[tl_my_pid];
    _drain_wakeup(me);

    if (mp_is_guest_thread() && mp_should_abort_io())
    {
        if (crawl_state.io_inited)
            game_ended(game_exit::save);
        return;
    }

    mp_check_pending_death();

    const bool safe_for_ui =
        (tiles.get_ui_state() == UI_NORMAL || tiles.get_ui_state() == UI_INIT)
        && !ui::has_layout()
        && mouse_control::current_mode() == MOUSE_MODE_COMMAND;

    if (safe_for_ui && !me.pending_shared_exp.empty())
        _apply_pending_shared_exp(me);

    if (me.needs_redraw && me.in_dungeon && me.alive && crawl_state.game_started
        && safe_for_ui)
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
    if (!me.pending_shared_exp.empty() && !ui::has_layout()
        && mouse_control::current_mode() == MOUSE_MODE_COMMAND)
    {
        _apply_pending_shared_exp(me);
    }
}

void mp_handle_join_request(const string& username, const string& guest_sock_path)
{
    if (!g_mp_initialized || username.empty() || guest_sock_path.empty())
        return;

    // Check if this username already has a disconnected living character (reconnect!)
    for (auto& p : g_players)
    {
        if (!p->is_host && p->username == username
            && p->character_ready && p->alive && !p->escaped && !p->connected
            && !p->pending_death && p->p_you && p->p_you->hp > 0)
        {
            p->socket_path = guest_sock_path;
            p->connected = true;
            // Re-initialize socket on reconnect via a helper thread if old worker ended
            // For now, if old thread exited, spawn a reconnect loop.
            if (p->worker.joinable())
                p->worker.detach();

            int rpid = p->id;
            const uint64_t my_gen = ++p->connection_gen;
            p->worker = std::thread([rpid, my_gen, guest_sock_path]() {
                _mp_block_process_signals();
                tl_my_pid = rpid;
                tl_my_gen = my_gen;
                std::unique_lock<std::mutex> lock(g_mp_mutex);
                try
                {
                MPPlayer& rp = *g_players[rpid];
                // Wait for previous worker thread (if still shutting down) to finish detaching
                while (rp.in_dungeon && !g_mp_shutting_down && rp.connection_gen == my_gen)
                    g_mp_cv.wait(lock);
                if (g_mp_shutting_down || !rp.connected || rp.connection_gen != my_gen)
                    return;

                _mp_switch_to(rpid);
                crawl_state.io_inited = false;
                // Reset TilesFramework so the reconnecting WebTiles client receives
                // a full map, player state, doll, and client_path (no stale diff cache!)
                {
                    TilesFramework fresh;
                    fresh.m_wakeup_fd = rp.wakeup_pipe[0];
                    tiles.swap_with(fresh);
                }
                tiles.m_sock_name = guest_sock_path;
                tiles.m_await_connection = true;
                if (!tiles.initialise())
                {
                    if (rp.connection_gen == my_gen)
                        rp.connected = false;
                    return;
                }
                crawl_state.io_inited = true;
                crawl_view.init_geometry();
                tiles.resize();
                // Re-insert into saved level (or reload from shared save if evicted!)
                level_id rlvl = rp.current_level;
                if (!rlvl.is_valid()
                    || (!g_levels.count(rlvl)
                        && (!g_shared_save || !g_shared_save->has_chunk(rlvl.describe()))))
                {
                    rlvl = level_id(BRANCH_DUNGEON, 1);
                    you.where_are_you = BRANCH_DUNGEON;
                    you.depth = 1;
                }
                rp.current_level = rlvl;
                rp.in_dungeon = true;
                crawl_state.game_started = true;
                crawl_state.need_save = true;
                you.save = g_shared_save;
                bool already = mp_before_load_level(level_id(), rlvl, LOAD_RESTART_GAME);
                if (!already)
                {
                    load_level(DNGN_STONE_STAIRS_UP_I, LOAD_RESTART_GAME, level_id());
                }
                else
                {
                    you.on_current_level = true;
                    you.set_level_visited(rlvl);
                    MPActiveLevel& lvl = *g_levels[rlvl];
                    for (int opid : lvl.players_present)
                        if (opid != rpid)
                            _place_or_sync_avatar(*lvl.lvl_env, *g_players[opid]);
                }

                if (!in_bounds(you.pos()) || env.mgrid(you.pos()) != NON_MONSTER)
                    you.position = _find_open_spawn_pos(env, in_bounds(you.pos()) ? you.pos() : coord_def(GXM / 2, GYM / 2));

                player_doll = rp.player_doll_base;
                rp.equipped_doll = player_doll;
                fill_doll_equipment(rp.equipped_doll);
                rp.has_equipped_doll = true;

                los_changed();
                crawl_view.set_player_at(you.pos(), true);
                mprf(MSGCH_PLAIN, "<yellow>Welcome back to multiplayer DCSS, %s!</yellow>",
                     rp.username.c_str());
                flush_prev_message();
                tiles.set_ui_state(UI_NORMAL);
                viewwindow();
                update_screen();
                tiles.set_need_redraw();
                tiles.redraw();
                tiles.flush_messages();
                mp_broadcast_message(make_stringf("<lightcyan>%s has reconnected!</lightcyan>",
                                                  rp.username.c_str()), rpid);
                if (g_levels.count(rlvl))
                    _wake_players(g_levels[rlvl]->players_present, true, rpid);

                try
                {
                    mp_run_guest_game_loop();
                }
                catch (const game_ended_condition& ge)
                {
                    if (ge.exit_reason == game_exit::win || ge.exit_reason == game_exit::leave)
                        rp.escaped = true;
                    else if (ge.exit_reason == game_exit::death || ge.exit_reason == game_exit::quit)
                        rp.alive = false;
                    if (rp.connection_gen == my_gen)
                        rp.connected = false;
                }
                catch (...)
                {
                    if (rp.connection_gen == my_gen)
                        rp.connected = false;
                }

                _mp_switch_to(rpid);
                if (rp.pending_death || you.hp <= 0)
                    rp.alive = false;
                if (g_mp_shutting_down)
                {
                    rp.in_dungeon = false;
                    tiles.send_exit_reason("saved", "Host saved and quit the co-op game. Your character was saved.");
                    tiles.flush_messages();
                    tiles.shutdown();
                    return;
                }
                if (rp.alive && !rp.escaped && g_shared_save)
                    mp_save_this_guest(false);
                auto lit = g_levels.find(rp.current_level);
                if (lit != g_levels.end())
                {
                    MPActiveLevel& lvl = *lit->second;
                    const bool was_last =
                        lvl.players_present.empty()
                        || (lvl.players_present.size() == 1
                            && lvl.players_present.count(rpid) == 1);
                    if (was_last && g_shared_save)
                    {
                        unwind_var<package*> save_guard(you.save, g_shared_save);
                        unwind_bool need_save_guard(crawl_state.need_save, true);
                        save_level(rp.current_level);
                    }
                    if (lvl.view_owner_pid == rpid)
                    {
                        _get_level_view(rp, rp.current_level)
                            .swap_out(*lvl.lvl_env);
                        lvl.view_owner_pid = -1;
                    }
                    lvl.players_present.erase(rpid);
                    _clear_player_monster_credits(lvl, rpid);
                    _remove_avatar_from_env(*lvl.lvl_env, rpid);
                    if (lvl.players_present.empty())
                        g_levels.erase(lit);
                    else
                        _wake_players(lvl.players_present, true, rpid);
                }
                if (g_shared_save && !g_mp_shutting_down)
                    g_shared_save->commit();
                rp.in_dungeon = false;
                tiles.flush_messages();
                tiles.shutdown();
                _signal_wakeup(*g_players[0]);
                g_mp_cv.notify_all();
                }
                catch (...)
                {
                    if (rpid >= 0 && rpid < (int)g_players.size())
                    {
                        MPPlayer& rp = *g_players[rpid];
                        if (rp.connection_gen == my_gen)
                            rp.connected = false;
                        rp.in_dungeon = false;
                        if (g_active_pid == rpid)
                            tiles.shutdown();
                    }
                    g_mp_cv.notify_all();
                }
            });
            return;
        }
    }

    // Create a brand new guest player slot
    int pid = (int)g_players.size();
    auto guest = make_unique<MPPlayer>();
    guest->id = pid;
    guest->username = username;
    guest->socket_path = guest_sock_path;
    guest->is_host = false;
    guest->connected = true;
    const uint64_t my_gen = ++guest->connection_gen;
    guest->alive = true;

    guest->p_you = new player();
    guest->p_options = new game_options(*g_players[0]->p_options);
    guest->p_options->game.name = username;
    guest->p_options->no_save = true;
    guest->p_crawl_state = new game_state();
    guest->p_clua = new CLua(true);
    guest->p_crawl_view = new crawl_view_geometry();
    // Share party-wide dungeon knowledge (TravelCache & StashTracker)!
    guest->p_travel_cache = g_players[0]->p_travel_cache;
    guest->p_stash = g_players[0]->p_stash;
    guest->p_mcache = new mcache_manager();
    guest->p_shopping_list = new ShoppingList();
    guest->p_companion_list = new map<mid_t, companion>();
    guest->p_apostles = new vector<apostle_data>();
    guest->p_xom_guardians = new vector<xom_guardian_data>();
    guest->p_msg = mp_create_message_ctx();
    guest->p_macro = mp_create_macro_ctx();
    guest->p_tiles = make_unique<TilesFramework>();
    guest->scratch_env = make_unique<crawl_environment>();
    guest->scratch_env->level_map_ids.init(INVALID_MAP_INDEX);
    guest->scratch_tile_env = make_unique<crawl_tile_environment>();
    guest->scratch_dungeon_events = make_unique<dgn_event_dispatcher>();
    guest->scratch_globallos = mp_create_globallos();
    _init_wakeup_pipe(*guest);
    guest->p_tiles->m_wakeup_fd = guest->wakeup_pipe[0];

    g_players.push_back(std::move(guest));
    g_players[pid]->worker = std::thread(_guest_thread_main, pid, my_gen);
}

void mp_handle_disconnect_request(const string& username)
{
    if (!g_mp_initialized)
        return;

    for (auto& p : g_players)
    {
        if (p->username == username && p->connected && !p->is_host)
        {
            p->connected = false;
            auto lit = g_levels.find(p->current_level);
            if (lit != g_levels.end())
            {
                MPActiveLevel& lvl = *lit->second;
                lvl.players_present.erase(p->id);
                _clear_player_monster_credits(lvl, p->id);
                _remove_avatar_from_env(*lvl.lvl_env, p->id);
                _wake_players(lvl.players_present, true, p->id);
            }
            _signal_wakeup(*p);
            g_mp_cv.notify_all();
            _mp_append_chronicle_event(
                username,
                p->current_level.is_valid() ? p->current_level.describe() : "?",
                p->p_you ? p->p_you->num_turns : 0,
                "Disconnected.");
            _mp_write_party_chronicle(false, false);
            mp_broadcast_message(make_stringf("<yellow>%s disconnected.</yellow>",
                                              username.c_str()),
                                 p->id);
            return;
        }
    }
}

bool mp_is_level_shared(const level_id& lid)
{
    auto it = g_levels.find(lid);
    if (it == g_levels.end())
        return false;
    return it->second->players_present.size() > 1;
}

bool mp_is_level_active(const level_id& lid)
{
    return g_mp_initialized && g_levels.count(lid) > 0;
}

void mp_excursion_go_to(const level_id& original, const level_id& next)
{
    if (!g_mp_initialized)
        return;

    MPPlayer& me = *g_players[tl_my_pid];
    const level_id cur = level_id::current();

    if (next == original)
    {
        // Returning from excursion to our real live level!
        if (me.in_excursion)
        {
            if (cur.is_valid() && cur != original && !g_levels.count(cur)
                && g_shared_save && you.level_visited(cur))
            {
                save_level(cur);
            }
            me.in_excursion = false;
            me.excursion_level = level_id();
        }
        you.where_are_you = original.branch;
        you.depth = original.depth;
        you.on_current_level = true;

        auto it = g_levels.find(me.current_level);
        if (it != g_levels.end())
        {
            MPActiveLevel& lvl = *it->second;
            real_env = lvl.lvl_env.get();
            real_tile_env = lvl.lvl_tile_env.get();
            real_dungeon_events = lvl.lvl_dungeon_events.get();
            mp_set_globallos(lvl.globallos);

            // Remove our avatar (if placed while we yielded during X-view)
            coord_def synced_pos;
            if (_find_avatar_in_env(*lvl.lvl_env, me.id))
            {
                _remove_avatar_from_env(*lvl.lvl_env, me.id, &synced_pos);
                if (in_bounds(synced_pos) && me.p_you->pos() != synced_pos)
                    me.p_you->position = synced_pos;
            }
            if (lvl.view_owner_pid != me.id)
            {
                if (lvl.view_owner_pid != -1)
                {
                    MPPlayer& prev_owner = *g_players[lvl.view_owner_pid];
                    _get_level_view(prev_owner, me.current_level)
                        .swap_out(*lvl.lvl_env);
                }
                _get_level_view(me, me.current_level)
                    .swap_in(*lvl.lvl_env);
                lvl.view_owner_pid = me.id;
            }
        }
        return;
    }

    // Leaving our live level (or previous excursion level) into an isolated
    // excursion scratch env so we NEVER clobber live shared levels!
    if (!me.in_excursion)
    {
        auto it = g_levels.find(me.current_level);
        if (it != g_levels.end())
        {
            MPActiveLevel& orig_lvl = *it->second;
            if (orig_lvl.view_owner_pid == me.id)
            {
                _get_level_view(me, me.current_level)
                    .swap_out(*orig_lvl.lvl_env);
                orig_lvl.view_owner_pid = -1;
            }
        }
        if (!me.excursion_env)
        {
            me.excursion_env = make_unique<crawl_environment>();
            me.excursion_env->level_map_ids.init(INVALID_MAP_INDEX);
            me.excursion_tile_env = make_unique<crawl_tile_environment>();
            me.excursion_dungeon_events = make_unique<dgn_event_dispatcher>();
            me.excursion_globallos = mp_create_globallos();
        }
    }
    else if (cur.is_valid() && cur != original && !g_levels.count(cur)
             && g_shared_save && you.level_visited(cur))
    {
        save_level(cur);
    }

    // If `next` is currently live on another player's floor, flush a fresh
    // snapshot of it to g_shared_save so LOAD_VISITOR sees up-to-date data.
    auto live_it = g_levels.find(next);
    if (live_it != g_levels.end() && g_shared_save && !live_it->second->players_present.empty())
    {
        int owner_pid = *live_it->second->players_present.begin();
        MPContextGuard ctx(owner_pid);
        save_level(next);
    }

    me.in_excursion = true;
    me.excursion_level = next;
    real_env = me.excursion_env.get();
    real_tile_env = me.excursion_tile_env.get();
    real_dungeon_events = me.excursion_dungeon_events.get();
    mp_set_globallos(me.excursion_globallos);

    you.where_are_you = next.branch;
    you.depth = next.depth;
    you.on_current_level = false;

    load_level(DNGN_STONE_STAIRS_DOWN_I, LOAD_VISITOR, level_id());
}

bool mp_before_load_level(const level_id& old_level, const level_id& new_level,
                          load_mode_type load_mode)
{
    if (!g_mp_initialized || load_mode == LOAD_VISITOR)
        return false;

    MPPlayer& me = *g_players[tl_my_pid];

    // 1. Leave old_level if we were on one
    if (old_level.is_valid() && g_levels.count(old_level))
    {
        MPActiveLevel& old_lvl = *g_levels[old_level];
        if (old_lvl.view_owner_pid == me.id)
        {
            _get_level_view(me, old_level)
                .swap_out(*old_lvl.lvl_env);
            old_lvl.view_owner_pid = -1;
        }
        old_lvl.players_present.erase(me.id);
        _clear_player_monster_credits(old_lvl, me.id);
        _remove_avatar_from_env(*old_lvl.lvl_env, me.id);

        if (old_lvl.players_present.empty())
        {
            // Nobody left on old_level: save it to shared .cs package and evict!
            _get_level_view(me, old_level)
                .swap_in(*old_lvl.lvl_env);
            old_lvl.view_owner_pid = me.id;
            if (old_level != new_level && load_mode == LOAD_ENTER_LEVEL)
            {
                if (env.level_state & LSTATE_DELETED)
                    delete_level(old_level);
                else
                    save_level(old_level);
            }
            _get_level_view(me, old_level)
                .swap_out(*old_lvl.lvl_env);
            old_lvl.view_owner_pid = -1;
            g_levels.erase(old_level);
        }
        else
        {
            // Other players remain on old_level -> keep it live and wake them!
            _wake_players(old_lvl.players_present, true);
        }
    }

    // 2. Enter new_level
    me.current_level = new_level;
    auto it = g_levels.find(new_level);
    if (it != g_levels.end())
    {
        // Level is ALREADY live in memory (another player is on it)!
        MPActiveLevel& new_lvl = *it->second;
        real_env = new_lvl.lvl_env.get();
        real_tile_env = new_lvl.lvl_tile_env.get();
        real_dungeon_events = new_lvl.lvl_dungeon_events.get();
        mp_set_globallos(new_lvl.globallos);

        if (new_lvl.view_owner_pid != -1 && new_lvl.view_owner_pid != me.id)
        {
            MPPlayer& prev_owner = *g_players[new_lvl.view_owner_pid];
            _get_level_view(prev_owner, new_level)
                .swap_out(*new_lvl.lvl_env);
        }
        _get_level_view(me, new_level)
            .swap_in(*new_lvl.lvl_env);
        new_lvl.view_owner_pid = me.id;
        new_lvl.players_present.insert(me.id);
        return true; // Already loaded in memory!
    }

    // Allocate fresh active level slot so load_level can load from save or generate
    auto new_lvl = make_unique<MPActiveLevel>();
    new_lvl->id = new_level;
    new_lvl->lvl_env = make_unique<crawl_environment>();
    new_lvl->lvl_env->level_map_ids.init(INVALID_MAP_INDEX);
    new_lvl->lvl_tile_env = make_unique<crawl_tile_environment>();
    new_lvl->lvl_dungeon_events = make_unique<dgn_event_dispatcher>();
    new_lvl->globallos = mp_create_globallos();
    new_lvl->players_present.insert(me.id);
    new_lvl->view_owner_pid = me.id;

    real_env = new_lvl->lvl_env.get();
    real_tile_env = new_lvl->lvl_tile_env.get();
    real_dungeon_events = new_lvl->lvl_dungeon_events.get();
    mp_set_globallos(new_lvl->globallos);
    g_levels[new_level] = std::move(new_lvl);
    return false;
}

void mp_after_load_level(const level_id& new_level, dungeon_feature_type stair_taken)
{
    UNUSED(stair_taken);
    if (!g_mp_initialized)
        return;

    MPPlayer& me = *g_players[tl_my_pid];
    me.current_level = new_level;
    auto it = g_levels.find(new_level);
    if (it == g_levels.end())
        return;

    MPActiveLevel& lvl = *it->second;
    _mp_repair_broken_scrolls_on_level();
    // Sync avatars of all OTHER players on this level into env
    for (int pid : lvl.players_present)
    {
        if (pid != me.id)
            _place_or_sync_avatar(*lvl.lvl_env, *g_players[pid]);
    }

    // If our landing tile is occupied by a teammate's avatar, step to adjacent open tile
    if (in_bounds(you.pos()) && env.mgrid(you.pos()) != NON_MONSTER)
    {
        monster* m = monster_at(you.pos());
        if (m && mp_is_player_avatar(*m))
            you.position = _find_open_spawn_pos(env, you.pos());
    }

    // Wake all other connected players so their WebTiles mp_teammates snapshot
    // reflects the floor transition immediately (as well as same-floor avatars).
    set<int> all_others;
    for (const auto& p : g_players)
        if (p->connected && p->in_dungeon && p->id != me.id)
            all_others.insert(p->id);
    _wake_players(all_others, true, me.id);

    if (mp_is_guest_thread() && me.alive && !me.escaped)
        mp_save_this_guest(true);
}

void mp_clear_guest_save_ptr()
{
    if (mp_is_guest_thread())
        you.save = nullptr;
}

void mp_purge_stale_avatars()
{
    if (!g_mp_initialized)
        return;
    for (int i = 0; i < MAX_MONSTERS; ++i)
    {
        monster& m = env.mons[i];
        if (m.alive() && m.props.exists(MP_PLAYER_ID_KEY))
        {
            if (in_bounds(m.pos()) && env.mgrid(m.pos()) == m.mindex())
                env.mgrid(m.pos()) = NON_MONSTER;
            m.reset();
        }
    }
}

static bool _mp_player_is_saveable(const MPPlayer& p)
{
    return p.in_dungeon && p.alive && !p.escaped && !p.pending_death
           && p.p_you && (p.p_you->hp > 0 || p.p_you->pending_revival);
}

static bool _mp_player_is_living(const MPPlayer& p)
{
    if (!p.alive || p.escaped || p.pending_death)
        return false;
    if (p.character_ready && p.p_you && p.p_you->hp <= 0 && !p.p_you->pending_revival)
        return false;
    return p.connected || p.in_dungeon;
}

void mp_save_this_guest(bool commit)
{
    if (!g_mp_initialized || !mp_is_guest_thread() || !g_shared_save || g_mp_shutting_down)
        return;
    MPPlayer& me = *g_players[tl_my_pid];
    if (!_mp_player_is_saveable(me))
        return;

    mp_save_guest_to_package(g_shared_save, _guest_save_prefix(me.username));
    if (commit)
        g_shared_save->commit();
}

void mp_save_all_guests_and_levels()
{
    if (!g_mp_initialized || !g_shared_save)
        return;

    const int orig_pid = g_active_pid;

    // 1. Save all living, saveable guest characters into g_shared_save
    for (size_t i = 1; i < g_players.size(); ++i)
    {
        MPPlayer& p = *g_players[i];
        if (!_mp_player_is_saveable(p))
            continue;
        MPContextGuard ctx(p.id);
        mp_save_guest_to_package(g_shared_save, _guest_save_prefix(p.username));
    }

    // 2. Save all active in-memory levels that won't be saved by the host's
    // own _save_game_exit(). Only skip host.current_level when the living host
    // is still actively present on it inside save_game(); when called from
    // delete_files() or mp_host_wait_for_guests() (dead/escaped host), that
    // level may still hold surviving guests and MUST be saved here.
    const MPPlayer& host = *g_players[0];
    auto host_lit = g_levels.find(host.current_level);
    const bool host_will_save_its_level =
        crawl_state.saving_game
        && _mp_player_is_saveable(host)
        && host_lit != g_levels.end()
        && host_lit->second->players_present.count(0) > 0;

    for (auto& kv : g_levels)
    {
        if (host_will_save_its_level && kv.first == host.current_level)
            continue;

        int owner_pid = -1;
        for (int pid : kv.second->players_present)
        {
            if (pid >= 0 && pid < (int)g_players.size()
                && _mp_player_is_saveable(*g_players[pid]))
            {
                owner_pid = pid;
                break;
            }
        }
        if (owner_pid < 0 && !kv.second->players_present.empty())
            owner_pid = *kv.second->players_present.begin();
        if (owner_pid < 0)
        {
            // Level may have just been emptied by mp_handle_disconnect_request()
            // before the guest's cleanup thread ran save_level() — find its
            // player so the floor is never lost unsaved.
            for (size_t i = 0; i < g_players.size(); ++i)
            {
                if (g_players[i]->current_level == kv.first && g_players[i]->p_you)
                {
                    owner_pid = (int)i;
                    break;
                }
            }
        }
        if (owner_pid < 0)
            continue;

        MPContextGuard ctx(owner_pid);
        // If this level was emptied via mp_handle_disconnect_request(), make
        // sure env points to the active level before calling save_level().
        real_env = kv.second->lvl_env.get();
        real_tile_env = kv.second->lvl_tile_env.get();
        real_dungeon_events = kv.second->lvl_dungeon_events.get();
        unwind_var<package*> save_guard(you.save, g_shared_save);
        unwind_bool need_save_guard(crawl_state.need_save, true);
        save_level(kv.first);
    }

    if (g_active_pid != orig_pid)
        _mp_switch_to(orig_pid);

    _mp_save_chronicle_chunk(g_shared_save);
    if (g_mp_had_multiplayer && !g_mp_chronicle_written)
        _mp_write_party_chronicle(false, true);
}

void mp_on_save_closed()
{
    g_shared_save = nullptr;
    for (auto& p : g_players)
        if (!p->is_host && p->p_you)
            p->p_you->save = nullptr;
}

bool mp_has_other_living_players()
{
    if (!g_mp_initialized)
        return false;
    for (auto& p : g_players)
    {
        if (p->id == tl_my_pid)
            continue;
        if (_mp_player_is_living(*p))
            return true;
    }
    return false;
}

bool mp_has_open_shared_save()
{
    return g_mp_initialized && g_shared_save != nullptr;
}

static bool _mp_has_connected_living_guests()
{
    for (size_t i = 1; i < g_players.size(); ++i)
    {
        if (_mp_player_is_living(*g_players[i]))
            return true;
    }
    return false;
}

void mp_host_wait_for_guests()
{
    if (!g_mp_initialized || mp_is_guest_thread())
        return;

    MPPlayer& host = *g_players[0];

    // Clean up host's floor membership (saving floor if host was last on it)
    if (host.in_dungeon)
    {
        auto lit = g_levels.find(host.current_level);
        if (lit != g_levels.end())
        {
            MPActiveLevel& lvl = *lit->second;
            const bool was_last =
                lvl.players_present.empty()
                || (lvl.players_present.size() == 1
                    && lvl.players_present.count(0) == 1);
            if (was_last && g_shared_save)
            {
                unwind_var<package*> save_guard(you.save, g_shared_save);
                unwind_bool need_save_guard(crawl_state.need_save, true);
                save_level(host.current_level);
            }
            if (lvl.view_owner_pid == 0)
            {
                _get_level_view(host, host.current_level)
                    .swap_out(*lvl.lvl_env);
                lvl.view_owner_pid = -1;
            }
            lvl.players_present.erase(0);
            _clear_player_monster_credits(lvl, 0);
            _remove_avatar_from_env(*lvl.lvl_env, 0);
            if (lvl.players_present.empty())
                g_levels.erase(lit);
            else
                _wake_players(lvl.players_present, true, 0);
        }
        if (g_shared_save)
            g_shared_save->commit();
        host.in_dungeon = false;
    }
    host.connected = false;
    real_env = host.scratch_env.get();
    real_tile_env = host.scratch_tile_env.get();
    real_dungeon_events = host.scratch_dungeon_events.get();
    mp_set_globallos(host.scratch_globallos);

    tiles.flush_messages();

    // Keep the authoritative Crawl process running while guests keep playing!
    while (!g_mp_shutting_down && !mp_host_seen_hups() && _mp_has_connected_living_guests())
    {
        _drain_wakeup(host);
        if (!tiles.mp_wait_for_control_or_wakeup())
            break;
    }

    // If SIGHUP interrupted the dead-host wait loop while guests were still
    // connected, save all active guests and levels before shutting down!
    if (g_shared_save)
    {
        unwind_var<package*> save_guard(you.save, g_shared_save);
        mp_save_all_guests_and_levels();
    }

    mp_shutdown();

    if (g_shared_save)
    {
        // Promote a surviving saved character to become the primary savefile
        // host for the next session! Prefer a re-rolled character belonging
        // to the original host username; otherwise promote the first living guest.
        int promoted_pid = -1;
        for (size_t i = 1; i < g_players.size(); ++i)
        {
            const MPPlayer& p = *g_players[i];
            if (!p.character_ready || !p.alive || p.escaped || !p.p_you || p.p_you->hp <= 0)
                continue;
            if (promoted_pid == -1 || p.username == host.username)
                promoted_pid = (int)i;
        }

        package* pkg = g_shared_save;
        string rename_from;
        string rename_to;

        if (promoted_pid >= 0)
        {
            MPPlayer& promoted = *g_players[promoted_pid];
            {
                MPContextGuard ctx(promoted_pid);
                mp_sync_worldgen_before_builder();
                mp_promote_current_player_to_primary_save(
                    pkg, _guest_save_prefix(promoted.username));
            }
            if (promoted.username != host.username)
            {
                rename_from = get_savedir_filename(host.username);
                rename_to = get_savedir_filename(promoted.username);
            }
            mp_on_save_closed();
            delete pkg;
            if (!rename_from.empty() && !rename_to.empty())
            {
                if (rename(rename_from.c_str(), rename_to.c_str()) != 0)
                    unlink(rename_from.c_str());
            }
        }
        else
        {
            // Whole party died or escaped -> permadeath, finalize chronicle and remove savefile!
            mp_finalize_party_chronicle();
            mp_on_save_closed();
            pkg->unlink();
            delete pkg;
        }
    }
}

bool mp_is_player_avatar(const monster& mon)
{
    return mon.props.exists(MP_PLAYER_ID_KEY);
}

int mp_avatar_player_id(const monster& mon)
{
    if (!mon.props.exists(MP_PLAYER_ID_KEY))
        return -1;
    return mon.props[MP_PLAYER_ID_KEY].get_int();
}

int mp_avatar_hurt(monster& avatar, const actor* agent, int amount,
                   beam_type flavour, kill_method_type kill_type)
{
    UNUSED(flavour);
    if (amount <= 0)
        return 0;

    int target_pid = mp_avatar_player_id(avatar);
    if (target_pid < 0 || target_pid >= (int)g_players.size())
        return 0;

    MPPlayer& target = *g_players[target_pid];
    if (!target.alive || !target.p_you)
        return 0;

    // Co-op self-harm parity: melee bumps swap places (never melee attack),
    // whereas player/ally spells, explosions, and effects that can hurt the
    // caster also hurt teammates!
    if (agent && agent->is_player() && kill_type == KILLED_BY_MONSTER)
        return 0;
    if (agent && agent->is_monster() && mp_is_player_avatar(*agent->as_monster())
        && kill_type == KILLED_BY_MONSTER)
    {
        return 0;
    }

    // Apply damage directly to the real player's HP
    const string attacker_name = (agent && agent->is_player())
                                 ? mp_current_player_name()
                                 : (agent ? agent->name(DESC_THE, true) : "something");
    target.p_you->hp -= amount;

    // Deliver combat message to target player's own message window
    {
        mp_message_ctx* prev_msg = mp_get_message_ctx();
        player* prev_you = real_you;
        mp_set_message_ctx(target.p_msg);
        real_you = target.p_you;
        mprf(MSGCH_DANGER, "%s hits you for %d damage! (HP: %d/%d)",
             uppercase_first(attacker_name).c_str(), amount,
             max(0, target.p_you->hp), target.p_you->hp_max);
        flush_prev_message();
        real_you = prev_you;
        mp_set_message_ctx(prev_msg);
    }

    if (target.p_you->hp <= 0)
    {
        target.p_you->hp = 0;
        target.pending_death = true;
        target.pending_death_cause = kill_type;
        target.pending_death_source = attacker_name;
        if (agent && agent->is_player())
            target.friendly_fire_by = mp_current_player_name();
        else
            target.friendly_fire_by.clear();
        avatar.hit_points = 0;
        // Clear avatar from grid so monsters stop hitting a fallen player
        if (in_bounds(avatar.pos()) && env.mgrid(avatar.pos()) == avatar.mindex())
            env.mgrid(avatar.pos()) = NON_MONSTER;
        avatar.reset();
    }
    else
    {
        avatar.hit_points = target.p_you->hp;
    }

    target.needs_redraw = true;
    _signal_wakeup(target);
    g_mp_cv.notify_all();
    return amount;
}

void mp_avatar_notify_message(const monster& avatar, const string& msg)
{
    int target_pid = mp_avatar_player_id(avatar);
    if (target_pid < 0 || target_pid >= (int)g_players.size())
        return;

    MPPlayer& target = *g_players[target_pid];
    if (!target.alive || !target.p_you || !target.connected)
        return;

    mp_message_ctx* prev_msg = mp_get_message_ctx();
    player* prev_you = real_you;
    mp_set_message_ctx(target.p_msg);
    real_you = target.p_you;
    mprf(MSGCH_PLAIN, "%s", msg.c_str());
    flush_prev_message();
    real_you = prev_you;
    mp_set_message_ctx(prev_msg);

    target.needs_redraw = true;
    _signal_wakeup(target);
    g_mp_cv.notify_all();
}

bool mp_get_player_doll(int pid, dolls_data& out_doll)
{
    if (!g_mp_initialized || pid < 0 || pid >= (int)g_players.size())
        return false;
    const MPPlayer& p = *g_players[pid];
    if (!p.has_equipped_doll)
        return false;
    out_doll = p.equipped_doll;
    return true;
}

set<int> mp_get_coupled_players(int pid)
{
    set<int> res;
    res.insert(pid);
    if (!g_mp_initialized || pid < 0 || pid >= (int)g_players.size())
        return res;
    const MPPlayer& p = *g_players[pid];
    if (!p.in_dungeon)
        return res;
    auto it = g_levels.find(p.current_level);
    if (it == g_levels.end())
        return res;
    return _compute_coupled_component(*it->second, pid);
}

void mp_apply_extended_sight(layers_type layers)
{
    if (!g_mp_initialized)
        return;

    const MPPlayer& me = *g_players[tl_my_pid];
    if (!me.in_dungeon)
        return;

    const set<int> coupled = mp_get_coupled_players(tl_my_pid);
    if (coupled.size() <= 1)
        return;

    for (int other_pid : coupled)
    {
        if (other_pid == tl_my_pid)
            continue;
        const MPPlayer& other = *g_players[other_pid];
        if (!other.in_dungeon || !other.alive || !other.connected)
            continue;
        const coord_def op = other.p_you->pos();
        if (!in_bounds(op) || you.see_cell(op))
            continue;

        // Extended sight: reveal teammate's tile even when we only share a visible monster!
        env.map_knowledge(op).clear_data();
        force_show_update_at(op, layers);
        env.map_knowledge(op).flags |= (MAP_SEEN_FLAG | MAP_VISIBLE_FLAG);
        env.visible.insert(op);
    }
}

int mp_monster_allowed_aut(const monster& mon, int player_dt)
{
    // Player avatars NEVER run monster AI
    if (mp_is_player_avatar(mon))
        return 0;

    if (!g_mp_initialized || player_dt <= 0)
        return player_dt;

    const MPPlayer& me = *g_players[tl_my_pid];
    if (!me.in_dungeon)
        return player_dt;

    auto it = g_levels.find(me.current_level);
    if (it == g_levels.end())
        return player_dt;

    MPActiveLevel& lvl = *it->second;
    const vector<int> all_active = _active_players_on_level(lvl);
    if (all_active.size() <= 1)
    {
        lvl.monster_aut_rem.erase(mon.mid);
        lvl.monster_other_actors.erase(mon.mid);
        return player_dt;
    }

    // Determine which active players on this level can currently see `mon`
    vector<int> viewers;
    bool i_can_see = false;
    for (int pid : all_active)
    {
        if (cell_see_cell(g_players[pid]->p_you->pos(), mon.pos(), LOS_DEFAULT))
        {
            viewers.push_back(pid);
            if (pid == me.id)
                i_can_see = true;
        }
    }

    // Case A: Unseen monster (no player has LOS) -> owned by nearest player on this floor
    if (viewers.empty())
    {
        lvl.monster_aut_rem.erase(mon.mid);
        lvl.monster_other_actors.erase(mon.mid);
        int nearest_pid = -1;
        int best_dist = INT_MAX;
        for (int pid : all_active)
        {
            int d = grid_distance(g_players[pid]->p_you->pos(), mon.pos());
            if (d < best_dist)
            {
                best_dist = d;
                nearest_pid = pid;
            }
        }
        return (nearest_pid == me.id) ? player_dt : 0;
    }

    // Case B: Exactly one player sees `mon` -> moves 1:1 with that player only!
    if (viewers.size() == 1)
    {
        lvl.monster_aut_rem.erase(mon.mid);
        lvl.monster_other_actors.erase(mon.mid);
        return (viewers[0] == me.id) ? player_dt : 0;
    }

    // Case C: Multiple players see `mon` -> active-viewer 1/N scaling!
    // Count distinct *other* viewers who have acted in sight of `mon` since
    // `me`'s previous move in sight of `mon`:
    // - If `me` is the only player acting (teammates idle), N = 1 (full 1x speed).
    // - If N active players take turns in sight, each gives dt / N (1x per round).
    if (!i_can_see)
        return 0;

    auto& by_player = lvl.monster_other_actors[mon.mid];
    set<int>& others = by_player[me.id];
    const int n = 1 + (int)others.size();
    others.clear();
    for (int opid : viewers)
    {
        if (opid != me.id)
            by_player[opid].insert(me.id);
    }

    // Fixed-point remainder in units of 1/2520 aut (LCM of 1..10) so exact
    // fractional auts are preserved even when `n` changes turn-to-turn.
    static constexpr int MP_AUT_SCALE = 2520;
    int& rem = lvl.monster_aut_rem[mon.mid];
    rem += (player_dt * MP_AUT_SCALE) / n;
    const int allowed = rem / MP_AUT_SCALE;
    rem %= MP_AUT_SCALE;
    return allowed;
}

bool mp_monster_can_act(const monster& mon)
{
    return !mp_is_player_avatar(mon);
}

void mp_after_monster_moved(monster& mon)
{
    if (!g_mp_initialized || !mon.alive())
        return;

    const MPPlayer& me = *g_players[tl_my_pid];
    auto it = g_levels.find(me.current_level);
    if (it == g_levels.end())
        return;

    MPActiveLevel& lvl = *it->second;
    for (int pid : _active_players_on_level(lvl))
    {
        if (pid == me.id)
            continue;
        if (cell_see_cell(g_players[pid]->p_you->pos(), mon.pos(), LOS_DEFAULT))
        {
            // If a monster walked into another player's sight during our turn,
            // don't let it chain a free extra move before that player sees it.
            if (!cell_see_cell(me.p_you->pos(), mon.pos(), LOS_DEFAULT))
                mon.speed_increment = min(mon.speed_increment, 79);
            g_players[pid]->needs_redraw = true;
            _signal_wakeup(*g_players[pid]);
        }
    }
}

void mp_world_reacts()
{
    if (!g_mp_initialized || !g_players[tl_my_pid]->in_dungeon)
    {
        world_reacts();
        return;
    }

    // Completely independent player clocks: never block waiting on another player!
    // Monsters are individually gated by mp_monster_allowed_aut() inside handle_monsters().
    world_reacts();

    MPPlayer& me = *g_players[tl_my_pid];
    if (mp_is_guest_thread() && me.alive && !me.escaped && (you.num_turns % 5 == 0))
        mp_save_this_guest(true);

    auto lit = g_levels.find(me.current_level);
    if (lit != g_levels.end())
    {
        // Live-update all other players on the same level so they see our move immediately
        _wake_players(lit->second->players_present, true, me.id);
    }

    mp_flush_deferred_more();
}

vector<player*> mp_other_living_players_on_current_level()
{
    vector<player*> res;
    if (!g_mp_initialized || g_active_pid < 0 || g_active_pid >= (int)g_players.size())
        return res;
    const MPPlayer& cur = *g_players[g_active_pid];
    if (!cur.in_dungeon || cur.in_excursion)
        return res;
    auto lit = g_levels.find(cur.current_level);
    if (lit == g_levels.end())
        return res;
    for (int pid : lit->second->players_present)
    {
        if (pid == g_active_pid)
            continue;
        const MPPlayer& p = *g_players[pid];
        if (p.in_dungeon && p.alive && !p.escaped && !p.pending_death
            && p.p_you && p.p_you->hp > 0 && in_bounds(p.p_you->pos()))
        {
            res.push_back(p.p_you);
        }
    }
    return res;
}

static string _mp_portal_key(const level_id& lid, const coord_def& pos)
{
    return make_stringf("%s@%d,%d", lid.describe().c_str(), pos.x, pos.y);
}

static bool _mp_player_entered_portal(const player& pl, const string& key)
{
    if (!pl.props.exists("mp_entered_portals"))
        return false;
    return pl.props["mp_entered_portals"].get_table().exists(key);
}

bool mp_has_entered_portal(const level_id& lid, const coord_def& pos)
{
    if (!g_mp_initialized || !mp_is_active_multiplayer())
        return false;
    return _mp_player_entered_portal(you, _mp_portal_key(lid, pos));
}

// Track open multi-player portals -> destination branch so _leave_level() does
// not delete a portal vault before remaining teammates have had a chance to enter.
static map<string, branch_type> g_mp_open_portals;

bool mp_record_portal_entry_and_should_close(const level_id& lid, const coord_def& pos,
                                             branch_type dest_br)
{
    if (!g_mp_initialized || !mp_is_active_multiplayer())
        return true;

    const string key = _mp_portal_key(lid, pos);
    you.props["mp_entered_portals"].get_table()[key] = true;

    // Check if any OTHER living character in the party has not yet entered this portal
    bool others_remaining = false;
    for (const auto& p : g_players)
    {
        if (p->id == tl_my_pid)
            continue;
        if (!p->character_ready || !p->alive || p->escaped || p->pending_death
            || !p->p_you || p->p_you->hp <= 0)
        {
            continue;
        }
        if (!_mp_player_entered_portal(*p->p_you, key))
        {
            others_remaining = true;
            break;
        }
    }

    if (others_remaining)
    {
        if (dest_br < NUM_BRANCHES)
            g_mp_open_portals[key] = dest_br;
        mp_broadcast_message(
            make_stringf("<lightcyan>%s entered a portal on %s — it remains open for teammates!</lightcyan>",
                         mp_current_player_name().c_str(),
                         lid.describe().c_str()),
            tl_my_pid);
        return false;
    }

    g_mp_open_portals.erase(key);
    return true;
}

bool mp_has_open_portal_to_branch(branch_type br)
{
    if (!g_mp_initialized || !mp_is_active_multiplayer() || br >= NUM_BRANCHES)
        return false;
    for (const auto& kv : g_mp_open_portals)
    {
        if (kv.second != br)
            continue;
        for (const auto& p : g_players)
        {
            if (!p->character_ready || !p->alive || p->escaped || p->pending_death
                || !p->p_you || p->p_you->hp <= 0)
            {
                continue;
            }
            if (!_mp_player_entered_portal(*p->p_you, kv.first))
                return true;
        }
    }
    return false;
}

int mp_scale_level_turn_ticks(int ticks)
{
    if (!g_mp_initialized || ticks <= 0)
        return ticks;
    const MPPlayer& me = *g_players[tl_my_pid];
    if (!me.in_dungeon || me.in_excursion)
        return ticks;
    auto lit = g_levels.find(me.current_level);
    if (lit == g_levels.end())
        return ticks;
    MPActiveLevel& lvl = *lit->second;
    const int n = (int)_active_players_on_level(lvl).size();
    if (n <= 1)
        return ticks;
    const int num = ticks + lvl.level_turn_rem;
    const int scaled = num / n;
    lvl.level_turn_rem = num % n;
    return scaled;
}

// =========================================================================
// Shared Co-op Progression
// =========================================================================

void mp_share_exp(int experience, xp_tracking_type xp_tracking)
{
    if (!g_mp_initialized || g_in_share_sync || experience <= 0)
        return;

    const int src_pid = tl_my_pid;

    for (auto& p : g_players)
    {
        if (p->id == src_pid || !p->in_dungeon || !p->alive || p->escaped)
            continue;

        // Defer gain_exp() to the recipient's own thread so level-up --more--
        // and stat-gain prompts never run on the killer's thread!
        p->pending_shared_exp.emplace_back(experience, xp_tracking);
        p->needs_redraw = true;
        _signal_wakeup(*p);
    }
}

void mp_share_gold(int new_gold)
{
    if (!g_mp_initialized || g_in_share_sync)
        return;

    unwind_bool guard(g_in_share_sync, true);
    g_shared_gold = max(0, new_gold);
    const int src_pid = tl_my_pid;

    for (auto& p : g_players)
    {
        if (p->id == src_pid || !p->p_you)
            continue;
        p->p_you->gold = g_shared_gold;
        if (p->in_dungeon && p->alive)
        {
            if (p->p_shopping_list && !p->p_shopping_list->empty())
            {
                MPContextGuard ctx(p->id);
                shopping_list.refresh();
            }
            p->needs_redraw = true;
            _signal_wakeup(*p);
        }
    }
}

void mp_share_spells(const vector<spell_type>& spells)
{
    if (!g_mp_initialized || g_in_share_sync || spells.empty())
        return;

    unwind_bool guard(g_in_share_sync, true);
    for (spell_type sp : spells)
        if (sp >= 0 && sp < NUM_SPELLS)
            g_shared_spells.set(sp, true);

    const int src_pid = tl_my_pid;
    const string src_name = mp_current_player_name();

    for (auto& p : g_players)
    {
        if (p->id == src_pid || !p->in_dungeon || !p->alive || p->escaped)
            continue;
        MPContextGuard ctx(p->id);
        if (you.has_mutation(MUT_INNATE_CASTER))
            continue;
        if (library_add_spells(spells, true))
        {
            mprf(MSGCH_PLAIN, "<lightcyan>%s added new spell(s) to the party spell library.</lightcyan>",
                 src_name.c_str());
            flush_prev_message();
            p->needs_redraw = true;
            _signal_wakeup(*p);
        }
    }
}

void mp_share_rune(rune_type rune)
{
    if (!g_mp_initialized || g_in_share_sync)
        return;

    unwind_bool guard(g_in_share_sync, true);
    if (rune >= 0 && rune < NUM_RUNE_TYPES)
        g_shared_runes.set(rune);

    const int src_pid = tl_my_pid;
    const string src_name = mp_current_player_name();

    for (auto& p : g_players)
    {
        if (p->id == src_pid || !p->p_you)
            continue;
        if (!p->p_you->runes[rune])
        {
            p->p_you->runes.set(rune);
            if (p->in_dungeon && p->alive)
            {
                MPContextGuard ctx(p->id);
                mprf(MSGCH_ORB, "<lightmagenta>%s collected the %s rune for the party! (%d runes total)</lightmagenta>",
                     src_name.c_str(), rune_type_name(rune), runes_in_pack());
                flush_prev_message();
                p->needs_redraw = true;
                _signal_wakeup(*p);
            }
        }
    }
}

void mp_share_orb()
{
    if (!g_mp_initialized || g_in_share_sync)
        return;

    unwind_bool guard(g_in_share_sync, true);
    g_shared_orb = true;

    const int src_pid = tl_my_pid;
    const string src_name = mp_current_player_name();

    for (auto& p : g_players)
    {
        if (p->id == src_pid || !p->p_you)
            continue;
        p->p_you->chapter = CHAPTER_ESCAPING;
        if (p->in_dungeon && p->alive && !p->escaped)
        {
            MPContextGuard ctx(p->id);
            mprf(MSGCH_ORB, "<lightmagenta>%s has picked up the Orb of Zot! Escape the dungeon!</lightmagenta>",
                 src_name.c_str());
            flush_prev_message();
            p->needs_redraw = true;
            _signal_wakeup(*p);
        }
    }
}

void mp_share_item_id(object_class_type base_type, int sub_type)
{
    if (!g_mp_initialized || g_in_share_sync)
        return;
    if (base_type != OBJ_POTIONS && base_type != OBJ_SCROLLS
        && base_type != OBJ_JEWELLERY && base_type != OBJ_WANDS)
    {
        return;
    }

    unwind_bool guard(g_in_share_sync, true);
    const int src_pid = tl_my_pid;
    for (auto& p : g_players)
    {
        if (p->id == src_pid || !p->p_you)
            continue;
        if (sub_type >= 0 && sub_type < 50)
            p->p_you->type_ids[base_type][sub_type] = true;
    }
}

void mp_share_level_visited(const level_id& level)
{
    if (!g_mp_initialized || g_in_share_sync || !level.is_valid())
        return;

    unwind_bool guard(g_in_share_sync, true);
    g_shared_visited_levels.insert(level);
    const int src_pid = tl_my_pid;
    for (auto& p : g_players)
    {
        if (p->id == src_pid || !p->p_you)
            continue;
        p->p_you->set_level_visited(level);
    }
}

bool mp_party_has_orb()
{
    return g_shared_orb;
}

bool mp_monster_should_goldify(const monster& mons)
{
    if (!g_mp_initialized)
        return have_passive(passive_t::goldify_corpses);

    // Gozag turns corpses to gold ONLY if the final blow / killing spell /
    // killing cloud came from a player who worships Gozag (and is not under penance).
    if (!mons.props.exists(MP_LAST_DAMAGE_PID_KEY))
        return false;

    const int pid = mons.props[MP_LAST_DAMAGE_PID_KEY].get_int();
    if (pid < 0 || pid >= (int)g_players.size())
        return false;
    const MPPlayer& killer = *g_players[pid];
    if (!killer.p_you)
        return false;
    return killer.p_you->religion == GOD_GOZAG
           && !killer.p_you->penance[GOD_GOZAG];
}

void mp_notify_player_died(kill_method_type kill_type, const string& killer_name)
{
    if (!g_mp_initialized)
        return;

    MPPlayer& me = *g_players[tl_my_pid];
    me.end_xl = you.experience_level;
    me.end_turns = you.num_turns;
    me.end_place = level_id::current().is_valid()
                   ? level_id::current().describe()
                   : (me.current_level.is_valid() ? me.current_level.describe() : "?");
    if (me.start_species.empty())
        me.start_species = species::name(you.species);
    if (me.start_job.empty())
        me.start_job = get_job_name(you.char_class);

    if (kill_type == KILLED_BY_WINNING)
    {
        me.escaped = true;
        me.end_outcome = "escaped";
        me.end_killer.clear();
        me.friendly_fire_by.clear();
        _mp_append_chronicle_event(
            mp_current_player_name(), me.end_place, me.end_turns,
            make_stringf("Escaped with the Orb of Zot! (XL %d, %d rune%s)",
                         me.end_xl, (int)you.runes.count(),
                         you.runes.count() == 1 ? "" : "s"));
        if (!me.is_host && g_shared_save)
        {
            mp_delete_guest_from_package(g_shared_save, _guest_save_prefix(me.username));
            g_shared_save->commit();
        }
        int still_inside = 0;
        for (auto& p : g_players)
            if (p->in_dungeon && p->alive && !p->escaped && p->id != me.id)
                still_inside++;

        if (still_inside > 0)
        {
            mp_broadcast_message(make_stringf("<yellow>%s escaped the dungeon with the Orb! (%d teammate(s) still escaping!)</yellow>",
                                              mp_current_player_name().c_str(), still_inside),
                                 me.id);
        }
        else
        {
            mp_broadcast_message("<yellow>Victory! Everyone in the party has escaped with the Orb of Zot!</yellow>",
                                 me.id);
        }
    }
    else if (kill_type == KILLED_BY_LEAVING)
    {
        me.escaped = true;
        me.end_outcome = "left";
        me.end_killer.clear();
        me.friendly_fire_by.clear();
        _mp_append_chronicle_event(
            mp_current_player_name(), me.end_place, me.end_turns,
            make_stringf("Left the dungeon early (XL %d).", me.end_xl));
        if (!me.is_host && g_shared_save)
        {
            mp_delete_guest_from_package(g_shared_save, _guest_save_prefix(me.username));
            g_shared_save->commit();
        }
        mp_broadcast_message(make_stringf("<yellow>%s left the dungeon early.</yellow>",
                                          mp_current_player_name().c_str()),
                             me.id);
    }
    else
    {
        me.alive = false;
        me.end_outcome = (kill_type == KILLED_BY_QUITTING) ? "quit" : "died";
        me.end_killer = killer_name;
        if (kill_type == KILLED_BY_QUITTING)
            me.friendly_fire_by.clear();
        if (!me.friendly_fire_by.empty())
        {
            _mp_append_chronicle_event(
                mp_current_player_name(), me.end_place, me.end_turns,
                make_stringf("Killed by teammate %s! (XL %d)",
                             me.friendly_fire_by.c_str(), me.end_xl));
        }
        if (!me.is_host && g_shared_save)
        {
            mp_delete_guest_from_package(g_shared_save, _guest_save_prefix(me.username));
            g_shared_save->commit();
        }
        mp_broadcast_message(make_stringf("<lightred>%s has died%s!</lightred>",
                                          mp_current_player_name().c_str(),
                                          killer_name.empty() ? "" : (" (" + killer_name + ")").c_str()),
                             me.id);
    }

    auto lit = g_levels.find(me.current_level);
    if (lit != g_levels.end())
    {
        MPActiveLevel& lvl = *lit->second;
        // Keep me.id in players_present until post-end_game cleanup so that
        // was_last_on_level saves the floor cleanly and dump_char() can still
        // inspect env; _active_players_on_level() already filters !alive/escaped.
        _remove_avatar_from_env(*lvl.lvl_env, me.id);
        _wake_players(lvl.players_present, true, me.id);
    }
    if (g_mp_had_multiplayer && !g_mp_chronicle_written)
        _mp_write_party_chronicle(false, false);
    g_mp_cv.notify_all();
}

void mp_record_note(const string& place, int turn, const string& text)
{
    if (!g_mp_initialized || text.empty())
        return;
    _mp_append_chronicle_event(mp_current_player_name(), place, turn, text);
}

void mp_record_morgue(const string& morgue_basename)
{
    if (!g_mp_initialized || tl_my_pid < 0 || tl_my_pid >= (int)g_players.size())
        return;
    g_players[tl_my_pid]->morgue_file = morgue_basename + ".txt";
    if (g_mp_had_multiplayer && !g_mp_chronicle_written)
        _mp_write_party_chronicle(false, false);
}

static void _mp_write_party_chronicle(bool finalized, bool saved_paused)
{
    if (!g_mp_initialized || !g_mp_had_multiplayer)
        return;
    if (g_mp_chronicle_written)
        return;
    if (finalized)
        g_mp_chronicle_written = true;

    const int64_t now_ts = (int64_t)time(nullptr);
    const int64_t start_ts = g_mp_session_start ? g_mp_session_start : now_ts;
    const string host_name = (!g_players.empty() && !g_players[0]->username.empty())
                             ? g_players[0]->username : "party";

    // Build complete roster: prior-session ended members + all session characters
    vector<MPRosterRecord> roster = g_mp_past_roster;
    for (const auto& p : g_players)
    {
        if (!p->character_ready && p->end_outcome.empty())
            continue;
        roster.push_back(_mp_snapshot_roster_record(*p));
    }

    int escaped_cnt = 0;
    int died_cnt = 0;
    int alive_cnt = 0;
    for (const auto& r : roster)
    {
        if (r.outcome == "escaped")
            ++escaped_cnt;
        else if (r.outcome == "died" || r.outcome == "quit")
            ++died_cnt;
        else if (r.outcome == "alive" || r.outcome == "disconnected" || r.outcome == "survived")
            ++alive_cnt;
    }

    string status_summary;
    if (finalized)
    {
        if (escaped_cnt > 0 && died_cnt == 0)
            status_summary = make_stringf("Full Party Victory (%d/%d escaped with the Orb!)",
                                          escaped_cnt, (int)roster.size());
        else if (escaped_cnt > 0)
            status_summary = make_stringf("Partial Escape (%d/%d escaped with the Orb, %d fallen)",
                                          escaped_cnt, (int)roster.size(), died_cnt);
        else
            status_summary = make_stringf("Party Defeated (0/%d escaped)", (int)roster.size());
    }
    else
    {
        status_summary = saved_paused ? "Saved / In Progress (" : "In Progress (";
        status_summary += make_stringf("%d alive", alive_cnt);
        if (died_cnt > 0)
            status_summary += make_stringf(", %d fallen", died_cnt);
        if (escaped_cnt > 0)
            status_summary += make_stringf(", %d escaped", escaped_cnt);
        status_summary += ")";
    }

    // Place party chronicles in <host_morgue_parent>/parties/ (on prod: /data/rcs/parties/)
    string mdir;
    if (!g_players.empty() && g_players[0]->p_options
        && !g_players[0]->p_options->morgue_dir.empty())
    {
        mdir = g_players[0]->p_options->morgue_dir;
    }
    else
        mdir = morgue_directory();
    while (mdir.size() > 1 && mdir.back() == FILE_SEPARATOR)
        mdir.pop_back();
    string base_dir = !mdir.empty() ? get_parent_directory(mdir) : "";
    if (base_dir.empty())
        base_dir = ".";
    string parties_dir = catpath(base_dir, "parties");
    check_mkdir("Parties directory", &parties_dir, true);

    if (g_mp_chronicle_filename.empty())
    {
        const string safe_host = strip_filename_unsafe_chars(host_name);
        g_mp_chronicle_filename = make_stringf("party-%s-%s.txt",
                                               _mp_format_utc_file_ts(start_ts).c_str(),
                                               safe_host.c_str());
    }
    const string chron_path = catpath(parties_dir, g_mp_chronicle_filename);
    const string tmp_path = chron_path + ".tmp";

    const int num_runes = (int)g_shared_runes.count();
#ifdef QUICK_CRAWL
    const bool is_quick = true;
    const string mode_label = string("Quick Crawl ") + Version::Long;
#else
    const bool is_quick = false;
    const string mode_label = string("DCSS ") + Version::Long;
#endif

    // 1. Atomically write human-readable party narrative (.txt)
    if (FILE* f = fopen_u(tmp_path.c_str(), "w"))
    {
        fprintf(f, "======================================================================\n");
        fprintf(f, "Multi-Crawl Party Chronicle%s\n",
                finalized ? "" : (saved_paused ? " [Saved]" : " [Live]"));
        fprintf(f, "======================================================================\n");
        fprintf(f, "Mode:     %s\n", mode_label.c_str());
        fprintf(f, "Seed:     %" PRIu64 "\n", crawl_state.seed);
        fprintf(f, "Host:     %s\n", host_name.c_str());
        fprintf(f, "%s %s\n", finalized ? "Outcome: " : "Status:  ", status_summary.c_str());
        fprintf(f, "Started:  %s\n", _mp_format_utc_iso(start_ts).c_str());
        fprintf(f, "%s %s\n", finalized ? "Ended:   " : "Updated: ", _mp_format_utc_iso(now_ts).c_str());
        fprintf(f, "Runes:    %d   |   Orb: %s\n", num_runes, g_shared_orb ? "Yes" : "No");
        fprintf(f, "\nParty Roster (%zu character%s):\n",
                roster.size(), roster.size() == 1 ? "" : "s");
        for (const auto& r : roster)
        {
            string fate;
            if (r.outcome == "escaped")
                fate = "Escaped with the Orb";
            else if (r.outcome == "left")
                fate = "Left the dungeon early";
            else if (r.outcome == "quit")
                fate = "Quit";
            else if (!r.friendly_fire_by.empty())
                fate = "Killed by teammate " + r.friendly_fire_by;
            else if (!r.killer.empty())
                fate = "Killed by " + r.killer;
            else if (r.outcome == "died")
                fate = "Died";
            else if (r.outcome == "alive")
                fate = saved_paused ? "Alive (saved)" : "Alive";
            else if (r.outcome == "disconnected")
                fate = saved_paused ? "Alive (saved)" : "Alive (disconnected)";
            else
                fate = r.outcome;

            fprintf(f, "  * %-14s (%s) - %s %s, XL %d, %s (%d turn%s) - %s",
                    r.name.c_str(), r.is_host ? "Host" : "Guest",
                    r.species.c_str(), r.job.c_str(),
                    r.xl, r.place.c_str(), r.turns, r.turns == 1 ? "" : "s",
                    fate.c_str());
            if (!r.morgue_file.empty())
                fprintf(f, " [morgue/%s/%s]", r.name.c_str(), r.morgue_file.c_str());
            fprintf(f, "\n");
        }

        fprintf(f, "\nChronicle (%zu events):\n", g_mp_party_events.size());
        fprintf(f, "Time UTC | Place   | Player         | Event\n");
        fprintf(f, "---------+---------+----------------+-----------------------------------------\n");
        for (const auto& ev : g_mp_party_events)
        {
            fprintf(f, "%s | %-7s | %-14s | %s\n",
                    _mp_format_utc_hms(ev.ts).c_str(),
                    ev.place.c_str(),
                    ev.player.c_str(),
                    ev.text.c_str());
        }
        fprintf(f, "======================================================================\n");
        fclose(f);
        if (rename(tmp_path.c_str(), chron_path.c_str()) != 0)
            unlink(tmp_path.c_str());
        g_mp_last_chronicle_write = now_ts;
    }

    if (!finalized)
        return;

    // 2. Append structured JSONL summary (party-log.jsonl) once upon finalization
    const string jsonl_path = catpath(parties_dir, "party-log.jsonl");
    if (FILE* jf = fopen_u(jsonl_path.c_str(), "a"))
    {
        fprintf(jf, "{\"started_utc\":%" PRId64 ",\"ended_utc\":%" PRId64
                    ",\"version\":\"%s\",\"quick_crawl\":%s,\"seed\":\"%" PRIu64 "\""
                    ",\"host\":\"%s\",\"outcome\":\"%s\",\"escaped\":%d,\"died\":%d"
                    ",\"total_chars\":%zu,\"runes\":%d,\"orb\":%s"
                    ",\"chronicle\":\"%s\",\"roster\":[",
                start_ts, now_ts,
                _mp_json_escape(Version::Long).c_str(),
                is_quick ? "true" : "false",
                crawl_state.seed,
                _mp_json_escape(host_name).c_str(),
                _mp_json_escape(status_summary).c_str(),
                escaped_cnt, died_cnt, roster.size(), num_runes,
                g_shared_orb ? "true" : "false",
                _mp_json_escape(g_mp_chronicle_filename).c_str());
        for (size_t i = 0; i < roster.size(); ++i)
        {
            const auto& r = roster[i];
            fprintf(jf, "%s{\"name\":\"%s\",\"is_host\":%s,\"species\":\"%s\",\"job\":\"%s\""
                        ",\"xl\":%d,\"turns\":%d,\"place\":\"%s\",\"outcome\":\"%s\""
                        ",\"killer\":\"%s\",\"friendly_fire_by\":\"%s\",\"morgue\":\"%s\"}",
                    i ? "," : "",
                    _mp_json_escape(r.name).c_str(),
                    r.is_host ? "true" : "false",
                    _mp_json_escape(r.species).c_str(),
                    _mp_json_escape(r.job).c_str(),
                    r.xl, r.turns,
                    _mp_json_escape(r.place).c_str(),
                    _mp_json_escape(r.outcome).c_str(),
                    _mp_json_escape(r.killer).c_str(),
                    _mp_json_escape(r.friendly_fire_by).c_str(),
                    _mp_json_escape(r.morgue_file).c_str());
        }
        fprintf(jf, "]}\n");
        fclose(jf);
    }
}

void mp_finalize_party_chronicle()
{
    _mp_write_party_chronicle(true, false);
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

void mp_broadcast_visible_message(const coord_def& where, const string& msg,
                                  msg_channel_type channel, int param)
{
    if (!g_mp_initialized || tl_my_pid < 0 || tl_my_pid >= (int)g_players.size())
        return;

    MPPlayer& me = *g_players[tl_my_pid];
    if (!me.in_dungeon || !me.p_you)
        return;
    const coord_def me_pos = me.p_you->pos();

    mp_message_ctx* prev_msg = mp_get_message_ctx();
    player* prev_you = real_you;

    for (auto& p : g_players)
    {
        if (p->id == tl_my_pid || !p->in_dungeon || !p->alive || !p->connected
            || !p->p_you || !p->p_msg || p->current_level != me.current_level)
        {
            continue;
        }
        auto vit = p->level_views.find(me.current_level);
        if (vit == p->level_views.end() || !vit->second)
            continue;
        const set<coord_def>& vis = vit->second->visible;
        if (!vis.count(where) && !vis.count(me_pos))
            continue;

        mp_set_message_ctx(p->p_msg);
        real_you = p->p_you;
        mprf(channel, param, "%s", msg.c_str());
        flush_prev_message();

        p->needs_redraw = true;
        _signal_wakeup(*p);
    }

    real_you = prev_you;
    mp_set_message_ctx(prev_msg);
    g_mp_cv.notify_all();
}

void mp_clear_constricted_by(mid_t constrictor_mid)
{
    if (!g_mp_initialized || constrictor_mid == 0)
        return;
    for (auto& p : g_players)
    {
        if (p->p_you && p->p_you->constricted_by == constrictor_mid)
            p->p_you->clear_constricted();
    }
}

void mp_clear_constricting_target(mid_t victim_mid)
{
    if (!g_mp_initialized || victim_mid == 0)
        return;
    for (auto& p : g_players)
    {
        if (!p->p_you || !p->p_you->constricting)
            continue;
        auto* vec = p->p_you->constricting;
        vec->erase(std::remove(vec->begin(), vec->end(), victim_mid), vec->end());
        if (vec->empty())
        {
            delete vec;
            p->p_you->constricting = nullptr;
        }
    }
}

void mp_on_monster_removed(monster& mons)
{
    if (!g_mp_initialized)
        return;
    const mid_t mid = mons.mid;
    for (auto& kv : g_levels)
    {
        kv.second->monster_aut_rem.erase(mid);
        kv.second->monster_other_actors.erase(mid);
    }
    mp_clear_constricted_by(mid);
    mp_clear_constricting_target(mid);

    const int cur_pid = g_active_pid;
    for (auto& p : g_players)
    {
        if (p->id == cur_pid || !p->p_you || !p->in_dungeon || !p->alive)
            continue;
        const bool has_beh = std::find(p->p_you->beholders.begin(),
                                       p->p_you->beholders.end(), mid)
                             != p->p_you->beholders.end();
        const bool has_fear = std::find(p->p_you->fearmongers.begin(),
                                        p->p_you->fearmongers.end(), mid)
                              != p->p_you->fearmongers.end();
        if (has_beh || has_fear)
        {
            MPContextGuard ctx(p->id);
            if (has_beh)
                you.remove_beholder(mons);
            if (has_fear)
                you.remove_fearmonger(&mons);
        }
    }
}

void mp_sync_worldgen_before_builder()
{
    if (!g_mp_initialized || g_players.empty() || !g_players[0]->p_you)
        return;
    const player& src = *g_players[0]->p_you;
    if (&src == &you)
        return;
    you.unique_creatures = src.unique_creatures;
    you.unique_items = src.unique_items;
    you.uniq_map_tags = src.uniq_map_tags;
    you.uniq_map_names = src.uniq_map_names;
    you.uniq_map_tags_abyss = src.uniq_map_tags_abyss;
    you.uniq_map_names_abyss = src.uniq_map_names_abyss;
    you.vault_list = src.vault_list;
}

void mp_sync_worldgen_after_builder()
{
    if (!g_mp_initialized || g_players.empty())
        return;
    for (auto& p : g_players)
    {
        if (!p->p_you || p->p_you == &you)
            continue;
        p->p_you->unique_creatures = you.unique_creatures;
        p->p_you->unique_items = you.unique_items;
        p->p_you->uniq_map_tags = you.uniq_map_tags;
        p->p_you->uniq_map_names = you.uniq_map_names;
        p->p_you->uniq_map_tags_abyss = you.uniq_map_tags_abyss;
        p->p_you->uniq_map_names_abyss = you.uniq_map_names_abyss;
        p->p_you->vault_list = you.vault_list;
    }
}

void mp_share_unique_creature(monster_type mt, bool created)
{
    if (!g_mp_initialized)
        return;
    for (auto& p : g_players)
    {
        if (p->p_you && p->p_you != &you)
            p->p_you->unique_creatures.set(mt, created);
    }
}

void mp_share_unique_item(int unrand_idx, unique_item_status_type status)
{
    if (!g_mp_initialized)
        return;
    if (unrand_idx <= UNRAND_START || unrand_idx >= UNRAND_LAST)
        return;
    for (auto& p : g_players)
    {
        if (p->p_you && p->p_you != &you)
            p->p_you->unique_items[unrand_idx - UNRAND_START] = status;
    }
}

vector<MPTeammateInfo> mp_get_teammates()
{
    vector<MPTeammateInfo> out;
    if (!g_mp_initialized || tl_my_pid < 0 || tl_my_pid >= (int)g_players.size())
        return out;

    const MPPlayer& me = *g_players[tl_my_pid];
    for (const auto& p : g_players)
    {
        if (p->id == tl_my_pid || !p->connected || !p->alive || p->escaped
            || !p->in_dungeon || !p->p_you)
        {
            continue;
        }
        MPTeammateInfo info;
        info.name = p->p_you->your_name.empty() ? p->username : p->p_you->your_name;
        const branch_type br = p->current_level.branch;
        if (br >= 0 && br < NUM_BRANCHES)
        {
            info.place = branches[br].shortname;
            info.depth = brdepth[br] > 1 ? p->current_level.depth : 0;
        }
        else
        {
            info.place = p->current_level.describe();
            info.depth = p->current_level.depth;
        }
        info.same_level = (me.in_dungeon && p->current_level == me.current_level);
        info.pos = p->p_you->pos();
        info.hp = p->p_you->hp;
        info.hp_max = p->p_you->hp_max;
        out.push_back(std::move(info));
    }
    return out;
}

#endif // MULTIPLAYER
