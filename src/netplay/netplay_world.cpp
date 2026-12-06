// CataDDA Multiplayer ("DDA MP") вЂ” host glue between the world simulation
// and the network transport (v1.5 "watch-and-remote-control"):
//  * per-turn ascii snapshots of the host's own view, streamed to sessions,
//  * remote KEYS decoded into DEFAULTMODE action ids for input injection.
//
// The snapshot is produced by temporarily flipping the tiles renderer to the
// ascii path (map::draw is skipped entirely in tiles mode), drawing into a
// private offscreen window, and reading the character/color grid back. The
// host's own UI is refreshed normally afterwards, so nothing is visible.

#include "netplay/netplay.h"
#include "netplay/inventory_source.h"
#include "netplay/netplay_region.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <list>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <sstream>
#include <string>
#include <vector>

#include "avatar.h"
#include "avatar_action.h"
#include "bionics.h"
#include "action.h"
#include "activity_actor_definitions.h"
#include "bubble_context.h"
#include "butchery.h"
#include "calendar.h"
#include "character_martial_arts.h"
#include "debug.h"
#include "construction.h"
#include "construction_group.h"
#include "computer.h"
#include "computer_session.h"
#include "dialogue.h"
#include "display.h"
#include "catacharset.h"
#include "color.h"
#include "creature.h"
#include "creature_tracker.h"
#include "craft_reservation.h"
#include "clzones.h"
#include "effect.h"
#include "effect_on_condition.h"
#include "field.h"
#include "field_type.h"
#include "flag.h"
#include "game.h"
#include "game_constants.h"
#include "gates.h"
#include "handle_liquid.h"
#include "item.h"
#include "item_group.h"
#include "itype.h"
#include "iexamine.h"
#include "input_context.h"
#include "json.h"
#include "json_loader.h"
#include "lightmap.h"
#include "map.h"
#include "map_memory.h"
#include "magic.h"
#include "map_selector.h"
#include "memory_fast.h"
#include "mission.h"
#include "monster.h"
#include "move_mode.h"
#include "monexamine.h"
#include "npctrade.h"
#include "npctrade_utils.h"
#include "npctalk.h"
#include "mtype.h"
#include "npc.h"
#include "options.h"
#include "output.h"
#include "ranged.h"
#include "recipe.h"
#include "recipe_dictionary.h"
#include "skill.h"
#include "panels.h"
#include "path_info.h"
#include "projectile.h"
#include "messages.h"
#include "cata_utility.h"
#include "string_formatter.h"
#include "smooth_lighting.h"
#include "submap.h"
#include "sounds.h"
#include "translations.h"
#include "trap.h"
#include "ui_manager.h"
#include "uilist.h"
#include "vehicle.h"
#include "vehicle_selector.h"
#include "veh_interact.h"
#include "veh_type.h"
#include "veh_utils.h"
#include "weather.h"
#include "overmapbuffer.h"
#include "worldfactory.h"

#include <chrono>
#include <cstdlib>

#if defined(TILES)
#   include "cached_options.h"
#   include "cata_tiles.h"
#   include "cursesport.h"
#   include "enums.h"       // MULTITILE_TYPE (open_ / broken subtiles)
#   include "sdltiles.h"    // tilecontext (cata_tiles instance, TILES builds)
#   include "units_utility.h" // angle_to_dir4
#   include "vehicle.h"
#endif

namespace netplay
{

/* ------------------------------------------------------------------ */
/* constants                                                           */
/* ------------------------------------------------------------------ */

/// Frame geometry. Must fit inside the 2x2 submap bubble (48x48 tiles) so
/// that lookups around the center stay in-bounds. DDA MP v4.0a-122: one extra
/// row keeps the client's native canvas taller than the display buffer, so the
/// map reaches the bottom edge instead of leaving a black strip below it.
static constexpr int FRAMEW = 45 + 4; // +2 tiles left / right of the game view
static constexpr int FRAMEH = 25 + 7; // +3 tiles above / below, +1 to fill the screen

/// File-local corpse marker, same pattern as cata_tiles.cpp / item.cpp.
static const itype_id itype_corpse( "corpse" );
/// Vehicle command constants (solid fuel unload, install test shortcut).
static const itype_id fuel_type_battery( "battery" );
static const itype_id fuel_type_animal( "animal" );
static const itype_id itype_plut_cell( "plut_cell" );
static const itype_id itype_water_clean( "water_clean" );
static const itype_id itype_water( "water" );
static const trait_id trait_DEBUG_HS( "DEBUG_HS" );

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

#if defined(TILES)
/// Map an nc_color to its base-color index (0..15; bold encodes as +8) by
/// exploiting that catacurses::wattron stores the resolved color in the
/// window's cursor state.
static int nccolor_to_base( const nc_color &c )
{
    static catacurses::window probe = catacurses::newwin( 1, 1, point( 0, 0 ) );
    wattron( probe, c );
    const int base = static_cast<int>( probe.get<cata_cursesport::WINDOW>()->FG );
    wattroff( probe, c );
    return base;
}
#else
static int nccolor_to_base( const nc_color & )
{
    return 7;
}
#endif

static std::string status_line_for( const avatar &u )
{
    const int hp = u.get_hp();
    const int hp_max = u.get_hp_max();
    const std::string timestr = to_string( calendar::turn );
    const std::string wname = get_weather().weather_id->name.translated();
    return string_format( netplay::fork_text( "HP: %d/%d | %s | %s" ), hp, hp_max, timestr, wname );
}

/* DDA MP v4.0a-165: typed event arguments. The client resolves these from
 * its own data pack, so its log reads in the client's language even when the
 * host formats its messages in another one. */
static std::string mp_ter_arg( map &here, const tripoint_bub_ms &p )
{
    if( here.has_furn( p ) ) {
        return std::string( "\x02" "F" ) + here.furn( p ).id().str();
    }
    return std::string( "\x02" "T" ) + here.ter( p ).id().str();
}

static std::string mp_creature_arg( const Creature *cr )
{
    if( const monster *mon = dynamic_cast<const monster *>( cr ) ) {
        return std::string( "\x02" "M" ) + mon->type->id.str();
    }
    // The host's own avatar answers disp_name() with "--"/"You"; another player
    // bumping into it must see the character's name instead.
    if( const avatar *av = dynamic_cast<const avatar *>( cr ) ) {
        return av->get_name();
    }
    return cr->disp_name(); // NPC names are proper nouns
}

static std::string mp_item_arg( const item &it )
{
    return std::string( "\x02" "I" ) + it.typeId().str();
}

#if defined(TILES)
/* DDA MP v3.7: authoritative light. mine_tiles previously sampled the
 * renderer's last-uploaded smooth-lighting texels, which lag this turn's
 * state by one render frame, while the lit_level byte of the same snapshot
 * comes from a visibility cache that map::draw refreshed moments earlier.
 * Whenever anything moved, the two disagreed: cells the host had already
 * hidden stayed "seen in detail" on the client (gray patches over a zero
 * light value), and still-lit cells cut to the memory look a turn early.
 * Encoding here, on the game thread, from the same fresh caches the next
 * render frame would encode from makes the texel and the lit_level byte
 * describe exactly the same state. */
static std::vector<smooth_lighting::lightmap_texel> mp_host_auth_light;
static bool mp_host_auth_light_ok = false;

static void mp_host_encode_light( map &here, const tripoint_bub_ms &center )
{
    mp_host_auth_light_ok = false;
    // the render frame encodes its own fill area with the same threshold;
    // our area is the mined bubble frame plus a margin so the client's
    // smooth filter never cross-samples cells we did not encode (its
    // assign() zero fill covers anything outside)
    smooth_lighting::lightmap_fill_settings s;
    static constexpr int frame_margin = 4;
    s.area = half_open_rectangle<point>(
        point( std::max( 0, center.x() - FRAMEW / 2 - frame_margin ),
               std::max( 0, center.y() - FRAMEH / 2 - frame_margin ) ),
        point( std::min( MAPSIZE_X, center.x() - FRAMEW / 2 + FRAMEW + frame_margin ),
               std::min( MAPSIZE_Y, center.y() - FRAMEH / 2 + FRAMEH + frame_margin ) ) );
    s.vision_threshold = here.get_visibility_variables_cache().vision_threshold;
    s.tint = true;
    // per tile sampling never reads the reach masks
    s.masks = false;
    mp_host_auth_light_ok = smooth_lighting::encode_lightmap_layer( here, center.z(), s, mp_host_auth_light );
}

static bool mp_host_fetch_auth_texel( const tripoint_bub_ms &p,
                                      smooth_lighting::lightmap_texel &t )
{
    if( !mp_host_auth_light_ok || mp_host_auth_light.empty() ) {
        return false;
    }
    const point pp = p.xy().raw();
    if( pp.x < 0 || pp.x >= MAPSIZE_X || pp.y < 0 || pp.y >= MAPSIZE_Y ) {
        return false;
    }
    t = mp_host_auth_light[smooth_lighting::light_index( pp )];
    return true;
}
#endif

/// Mine per-cell tileset sprite ids for the client's tileset replay renderer.
/// Mirrors what cata_tiles::draw would have resolved for the same cells:
///  - visible cells: terrain/furniture/trap right off the map, plus monsters
///    and the uppermost ground item;
///  - unseen cells: the viewer's map memory (ter + f_/vp_/tr_ decoration id).
/// Vehicles are not mined in v1 (they fall back to the black cell / the
/// host's ascii frame for referenced glyphs).
/* DDA MP: local trait handle for the INATTENTIVE attitude badge check. */
static const trait_id trait_INATTENTIVE( "INATTENTIVE" );

/* DDA MP v3.9: diagnostics master switch. When false, no netplay_tiles.log /
 * netplay_light_trace.log lines are produced by this TU (mine traces,
 * snapshot size logs). Flip to true and rebuild to re-enable. */
/* DDA MP v3.9: diagnostics master switch вЂ” built-in (mp_diag_dir).
 * Off by default; the host menu can switch it on, DDA_MP_DIAG overrides. */
static bool mp_netplay_diag_on()
{
    return mp_diag_enabled();
}

/* DDA MP v4.0a-2: each netplay avatar keeps its OWN map memory on the host,
 * keyed by its stable unique id ("netplay_avatar:<nick>"). Freshly seen
 * tiles are memorized here and replayed to the owning client, so an avatar
 * never sees through the host player's eyes; memory is RAM-only and starts
 * fresh after a host restart. */
static std::map<std::string, map_memory> av_mem_store;

static map_memory &av_mem_for( const npc &n )
{
    return av_mem_store[n.get_unique_id()];
}

/* DDA MP v4.0a-259: always-on vehicle control trace. The user's launcher
 * does not set DDA_MP_DIAG, so the regular diag log is empty; this one line
 * per ^ / drive key pinpoints whether the host found controls and moved the
 * vehicle. */
static void mp_ctrl_log( const std::string &s )
{
    if( std::FILE *f = std::fopen( ( PATH_INFO::config_dir() + "netplay_control.log" ).c_str(),
                                   "a" ) ) {
        std::fputs( s.c_str(), f );
        std::fputc( '\n', f );
        std::fclose( f );
    }
}

static void mp_render_memory( const memorized_tile &mt, tile_cell &t )
{
    // DDA MP v4.0a-114: ship the memory itself as well. The native renderer
    // reads map memory (not the live tile) for anything outside the viewer's
    // sight, so the client rebuilds it in its own avatar's memory.
    t.mem_ter = mt.get_ter_id();
    t.mem_dec = mt.get_dec_id();
    t.mem_ter_sub = static_cast<uint8_t>( mt.get_ter_subtile() );
    t.mem_ter_rot = static_cast<uint8_t>( mt.get_ter_rotation() );
    t.mem_dec_sub = static_cast<uint8_t>( mt.get_dec_subtile() );
    t.mem_dec_rot = static_cast<uint8_t>( mt.get_dec_rotation() );
    t.mem_sym = static_cast<uint32_t>( mt.symbol );
    if( !mt.get_ter_id().empty() ) {
        t.ter = mt.get_ter_id();
        t.ter_sub = static_cast<uint8_t>( mt.get_ter_subtile() );
        t.ter_rot = static_cast<uint8_t>( mt.get_ter_rotation() );
        t.light = static_cast<uint8_t>( static_cast<int>( lit_level::MEMORIZED ) );
    }
    const std::string &dec = mt.get_dec_id();
    // DDA MP v4.0a-251: a memorized vehicle part must not become a live
    // override on the native path (that drew remembered cars bright). It is
    // flagged so the client's override queue skips it; the replay backend can
    // still draw the sprite with the cell's MEMORIZED light.
    if( string_starts_with( dec, "vp_" ) ) {
        t.vpart = dec;
        t.vpart_sub = static_cast<uint8_t>( mt.get_dec_subtile() );
        t.vpart_rot = static_cast<uint8_t>( mt.get_dec_rotation() );
        t.flags |= 128;
    } else if( string_starts_with( dec, "f_" ) ) {
        t.furn = dec;
        t.furn_sub = static_cast<uint8_t>( mt.get_dec_subtile() );
        t.furn_rot = static_cast<uint8_t>( mt.get_dec_rotation() );
    } else if( string_starts_with( dec, "tr_" ) ) {
        t.trap = dec;
    }
}

static void mine_tiles( snapshot &out, avatar &u, Character *viewer, map &here,
                        const tripoint_bub_ms &center )
{
    out.tiles.reserve( static_cast<size_t>( FRAMEW ) * FRAMEH );
    // DDA MP v4.0a-2: memory bookkeeping per viewer. The host player uses
    // its own avatar memory; every netplay avatar npc gets its own entry in
    // av_mem_store. Watcher sessions (no viewer) keep the v3.x behavior.
    npc *npc_viewer = viewer != nullptr ? dynamic_cast<npc *>( viewer ) : nullptr;
    if( viewer == nullptr ) {
        // Ensure the memory regions this frame touches are valid before reading.
        u.prepare_map_memory_region(
            here.get_abs( center + tripoint_rel_ms( -FRAMEW / 2, -FRAMEH / 2, 0 ) ),
            here.get_abs( center + tripoint_rel_ms( FRAMEW / 2, FRAMEH / 2, 0 ) ) );
    } else if( npc_viewer != nullptr ) {
        map_memory &mm = av_mem_for( *npc_viewer );
        mm.prepare_region(
            here.get_abs( center + tripoint_rel_ms( -FRAMEW / 2, -FRAMEH / 2, 0 ) ),
            here.get_abs( center + tripoint_rel_ms( FRAMEW / 2, FRAMEH / 2, 0 ) ) );
    }
    // DDA MP v4.0a-2: sight facts and attitude badges belong to the viewer
    // (a bound client's avatar npc); watcher sessions keep the v3.x behavior
    // of checking everything against the host player.
    Character &self = viewer != nullptr ? *viewer : u;
    const auto &viscache = here.get_cache_ref( center.z() ).visibility_cache;
    // DDA MP debug: per-cell trace of the mined light facts for the first 2
    // snapshots, one line into netplay_light_trace.log per cell, to compare
    // cell for cell with the client's rows (prefix H) and the blue-tile issue.
    static int mp_light_trace_frame = 0;
    static std::string mp_light_trace;
    const bool mp_light_trace_this = mp_netplay_diag_on() &&
        ( mp_light_trace_frame < 4 ||
        ( mp_light_trace_frame < 400 && mp_light_trace_frame % 96 < 2 ) );
    for( int dy = 0; dy < FRAMEH; dy++ ) {
        for( int dx = 0; dx < FRAMEW; dx++ ) {
            const tripoint_bub_ms p( center + tripoint_rel_ms( dx - FRAMEW / 2,
                                     dy - FRAMEH / 2, 0 ) );
            tile_cell t;
            if( here.inbounds( p ) ) {
                const lit_level ll = viscache[p.x()][p.y()];
                t.light = static_cast<uint8_t>( static_cast<int>( ll ) );
#if defined( TILES )
                // DDA MP v3.7: sample the authoritative texel encoded from
                // this turn's fresh visibility/light caches (see
                // mp_host_encode_light). The a channel rides the same
                // renderer-state facts as the color bytes.
                smooth_lighting::lightmap_texel lt{};
                if( mp_host_fetch_auth_texel( p, lt ) ) {
                    // DDA MP v4.0a-228: a MEMORIZED cell must not carry the
                    // live daylight texel. Keep the texel (the client needs it
                    // to paint memory) but dim it, so remembered interiors do
                    // not look brighter on the client than on the host.
                    if( ll == lit_level::MEMORIZED ) {
                        lt.r = static_cast<uint8_t>( static_cast<int>( lt.r ) * 35 / 100 );
                        lt.g = static_cast<uint8_t>( static_cast<int>( lt.g ) * 35 / 100 );
                        lt.b = static_cast<uint8_t>( static_cast<int>( lt.b ) * 35 / 100 );
                    }
                    // the color bytes are always the authoritative state of
                    // this turn: an empty texel is a valid "not seen"
                    t.flags |= 16;
                    if( lt.a & smooth_lighting::texel_barrier ) {
                        t.flags |= 8;
                    }
                    if( lt.a & smooth_lighting::texel_detail ) {
                        t.flags |= 32;
                    }
                    t.light_r = lt.r;
                    t.light_g = lt.g;
                    t.light_b = lt.b;
                    if( mp_light_trace_this ) {
                        mp_light_trace += string_format(
                                              "H f=%02d y=%02d x=%02d ll=%d r=%3d g=%3d b=%3d a=%d\n",
                                              mp_light_trace_frame, dy, dx,
                                              static_cast<int>( ll ), lt.r, lt.g, lt.b, lt.a );
                    }
                } else if( mp_light_trace_this ) {
                    mp_light_trace += string_format(
                                          "H f=%02d y=%02d x=%02d ll=%d miss\n",
                                          mp_light_trace_frame, dy, dx,
                                          static_cast<int>( ll ) );
                }
#endif
                // DDA MP v4.0a-2: for a bound client's own POV, the tile its
                // avatar stands on is always visible (the engine always
                // renders the player sprite at the screen center; some tile
                //зѕЋжњЇ have their position LOS-filtered otherwise).
                const bool centered = viewer != nullptr && p == viewer->pos_bub();
                const bool visible = ( ll != lit_level::BLANK && ll != lit_level::DARK &&
                                       ll != lit_level::MEMORIZED ) || centered;
                if( visible ) {
                    const ter_id &tid = here.ter( p );
                    if( tid ) {
                        t.ter = tid.id().str();
#if defined(TILES)
                        // Exact multi-tile variant the host renderer resolves.
                        if( tilecontext ) {
                            int sub = 0;
                            int rot = 0;
                            tilecontext->netplay_probe_terrain( p, sub, rot );
                            t.ter_sub = static_cast<uint8_t>( sub );
                            t.ter_rot = static_cast<uint8_t>( rot );
                        }
#endif
                    }
                    const furn_id &fid = here.furn( p );
                    if( fid ) {
                        t.furn = fid.id().str();
#if defined(TILES)
                        if( tilecontext ) {
                            int sub = 0;
                            int rot = 0;
                            tilecontext->netplay_probe_furniture( p, sub, rot );
                            t.furn_sub = static_cast<uint8_t>( sub );
                            t.furn_rot = static_cast<uint8_t>( rot );
                        }
#endif
                    }
                    // DDA MP v4.0a-2: remember what the avatar's own eyes
                    // just saw so later darkness replays ITS memory.
                    if( npc_viewer != nullptr ) {
                        map_memory &mm = av_mem_for( *npc_viewer );
                        if( !t.ter.empty() ) {
                            mm.set_tile_terrain( here.get_abs( p ), t.ter,
                                                 t.ter_sub, t.ter_rot );
                        }
                        if( !t.furn.empty() ) {
                            mm.set_tile_decoration( here.get_abs( p ), t.furn,
                                                    t.furn_sub, t.furn_rot );
                        }
                        if( !t.trap.empty() ) {
                            mm.set_tile_decoration( here.get_abs( p ), t.trap, 0, 0 );
                        }
                    }
                    // DDA MP v4.0a-135: graffiti sprayed on the tile.
                    if( here.has_graffiti_at( p ) ) {
                        t.graffiti = here.graffiti_at( p );
                    }
                    const trap &tr = here.tr_at( p );
                    if( !tr.is_null() && tr.can_see( p, self ) ) {
                        t.trap = tr.loadid.id().str();
                    }
                    // DDA MP v4.0a-114: the field the host's renderer draws
                    // here (displayed_field_type is the same choice the ascii
                    // draw makes; intensity selects its sprite).
                    const field &fld = here.field_at( p );
                    if( fld.field_count() > 0 ) {
                        const field_type_id &ft = fld.displayed_field_type();
                        const field_entry *fe = ft ? fld.find_field( ft, false ) : nullptr;
                        if( fe != nullptr ) {
                            t.field = ft.id().str();
                            t.field_intensity = static_cast<uint8_t>(
                                                    std::min( fe->get_field_intensity(), 255 ) );
                        }
                        // DDA MP v4.0a-366: keep every field, not just the
                        // displayed one. The client mirror must answer
                        // field_at()/field_count() like the host.
                        snapshot::field_tile ftile;
                        ftile.index = static_cast<int>( out.tiles.size() );
                        for( const auto &field_pair : fld ) {
                            const field_entry &entry = field_pair.second;
                            if( !entry.is_field_alive() ) {
                                continue;
                            }
                            snapshot::field_desc fd;
                            fd.type = entry.get_field_type().id().str();
                            fd.intensity = static_cast<uint8_t>(
                                               std::min( entry.get_field_intensity(), 255 ) );
                            ftile.fields.push_back( std::move( fd ) );
                        }
                        if( !ftile.fields.empty() ) {
                            out.field_tiles.push_back( std::move( ftile ) );
                        }
                    }
                    monster *m = get_creature_tracker().creature_at<monster>( p );
                    if( m != nullptr && m->type != nullptr && m->type->id.is_valid() ) {
                        t.critter = m->type->id.str();
#if defined(TILES)
                        // DDA MP v3.8: facing flip and effect overlays the
                        // host's own renderer would draw.
                        if( tilecontext ) {
                            int rot = -2;
                            std::vector<std::string> ovls;
                            tilecontext->netplay_probe_monster( *m, rot, ovls );
                            t.critter_rot = static_cast<int8_t>( rot );
                            for( size_t oi = 0; oi < ovls.size(); oi++ ) {
                                if( oi != 0 ) {
                                    t.critter_overlays += ';';
                                }
                                t.critter_overlays += ovls[oi];
                            }
                            // DDA MP v3.8.1: the attitude icon the host's
                            // draw_critter_at paints last (fixed light, no
                            // flip). Bit0 = sees the host viewer (after the
                            // INATTENTIVE check), high bits = Attitude.
                            if( show_creature_overlay_icons ) {
                                const bool sees_p = m->sees( here, self ) &&
                                                    !self.has_trait( trait_INATTENTIVE );
                                t.critter_badge = static_cast<uint8_t>(
                                                      static_cast<int>( m->attitude_to( self ) ) << 1 |
                                                      ( sees_p ? 1 : 0 ) );
                            }
                            if( mp_light_trace_this ) {
                                mp_light_trace += string_format(
                                                      "HC f=%02d y=%02d x=%02d src=mon id=%s rot=%d badge=%d ovl=%s\n",
                                                      mp_light_trace_frame, dy, dx, t.critter.c_str(),
                                                      static_cast<int>( t.critter_rot ),
                                                      static_cast<int>( t.critter_badge ),
                                                      t.critter_overlays.c_str() );
                            }
                        }
#endif
                    } else {
                        // DDA MP: NPC sprites (non-hostile humans are not in
                        // the monster tracker as mon_* ids).
                        const Creature *cr = get_creature_tracker().creature_at( p );
                        const npc *n = cr != nullptr && cr->is_npc()
                                       ? static_cast<const npc *>( cr )
                                       : nullptr;
                        if( n != nullptr && !n->symbol().empty() ) {
#if defined(TILES)
                            // DDA MP v3.8: exact appearance (base id honored
                            // below, plus facing flip and clothing overlays).
                            std::string base_id;
                            std::vector<std::string> ovls;
                            if( tilecontext ) {
                                int rot = -2;
                                tilecontext->netplay_probe_character( *n, base_id, rot, ovls );
                                t.critter = n->male ? "npc_male" : "npc_female";
                                t.critter_rot = static_cast<int8_t>( rot );
                                for( size_t oi = 0; oi < ovls.size(); oi++ ) {
                                    if( oi != 0 ) {
                                        t.critter_overlays += ';';
                                    }
                                    t.critter_overlays += ovls[oi];
                                }
                                // DDA MP v3.8.1: attitude icon, same fact as
                                // draw_critter_at paints over the npc sprite.
                                if( show_creature_overlay_icons ) {
                                    const bool sees_p = n->sees( here, self ) &&
                                                        !self.has_trait( trait_INATTENTIVE );
                                    t.critter_badge = static_cast<uint8_t>(
                                                          static_cast<int>( n->attitude_to( self ) ) << 1 |
                                                          ( sees_p ? 1 : 0 ) );
                                }
                                if( mp_light_trace_this ) {
                                    mp_light_trace += string_format(
                                                          "HC f=%02d y=%02d x=%02d src=npc base=%s rot=%d badge=%d ovl=%s\n",
                                                          mp_light_trace_frame, dy, dx, base_id.c_str(),
                                                          static_cast<int>( t.critter_rot ),
                                                          static_cast<int>( t.critter_badge ),
                                                          t.critter_overlays.c_str() );
                                }
                            } else {
                                t.critter = n->male ? "npc_male" : "npc_female";
                            }
#else
                            t.critter = n->male ? "npc_male" : "npc_female";
#endif
                        }
                    }
                    // DDA MP: the host avatar is not tracked as a critter.
                    if( p == u.pos_bub() ) {
#if defined(TILES)
                        std::string base_id = u.male ? "player_male" : "player_female";
                        std::vector<std::string> ovls;
                        if( tilecontext ) {
                            int rot = -2;
                            tilecontext->netplay_probe_character( u, base_id, rot, ovls );
                            t.critter_rot = static_cast<int8_t>( rot );
                            for( size_t oi = 0; oi < ovls.size(); oi++ ) {
                                if( oi != 0 ) {
                                    t.critter_overlays += ';';
                                }
                                t.critter_overlays += ovls[oi];
                            }
                            if( mp_light_trace_this ) {
                                mp_light_trace += string_format(
                                                      "HC f=%02d y=%02d x=%02d src=ava base=%s rot=%d ovl=%s\n",
                                                      mp_light_trace_frame, dy, dx, base_id.c_str(),
                                                      static_cast<int>( t.critter_rot ),
                                                      t.critter_overlays.c_str() );
                            }
                        }
                        t.critter = base_id;
#else
                        t.critter = u.male ? "player_male" : "player_female";
#endif
                    }
                    {
                        const maptile &tile = here.maptile_at( p );
                    if( tile.get_item_count() > 0
                        && here.field_at( p ).displayed_field_type().obj().display_items ) {
                        // DDA MP v3.9.1: the tileset's item-layer sprites (the
                        // "layering.json" contexts) draw for ANY rendered cell
                        // with matching items - draw_field_or_item gates the
                        // layers on plain cell visibility only. Items seen as
                        // plain sprites need the stricter sees_some_items
                        // radius (that is why the host shows the dish rack
                        // content from farther away than the item itself).
                        if( here.sees_some_items( p, self ) ) {
                            // DDA MP: the game would also paint the
                            // highlight_item marker here; stream that fact.
                            t.flags |= 1;
                            if( tile.get_item_count() > 1 ) {
                                t.flags |= 2;
                            }
                            const item &itm = tile.get_uppermost_item();
                            const mtype *mon = itm.get_mtype();
                            t.item = ( itm.typeId() == itype_corpse && mon != nullptr )
                                     ? "corpse_" + mon->id.str()
                                     : itm.typeId().str();
                            // DDA MP v3.9.1: the variant the host renderer
                            // draws this item with (draw_item passes
                            // itype_variant().id into the tile lookup).
                            t.item_variant = itm.has_itype_variant()
                                             ? itm.itype_variant().id : "";
                            // DDA MP v4.0a-238: the revival "!" is a host fact
                            // (corpse flags/damage), not derivable from the
                            // streamed type; send it as a tile flag.
                            for( const item &it2 : here.i_at( p ) ) {
                                if( it2.can_revive() ) {
                                    t.flags |= 128;
                                    break;
                                }
                            }
                        }
                        // DDA MP v4.0a-239: the real items on this tile, so the
                        // client's native renderer draws the top item, its
                        // layering contexts, the pile badge and the revival "!"
                        // with the tile's own light - exactly like the host.
                        {
                            snapshot::item_tile mp_it;
                            mp_it.index = static_cast<int>( out.tiles.size() );
                            for( const item &gi : here.i_at( p ) ) {
                                if( mp_it.items.size() >= 8 ) {
                                    break;
                                }
                                snapshot::item_desc d;
                                const mtype *mon = gi.get_mtype();
                                d.type = gi.typeId().str();
                                d.variant = gi.has_itype_variant() ? gi.itype_variant().id : "";
                                if( gi.typeId() == itype_corpse && mon != nullptr ) {
                                    d.mtype = mon->id.str();
                                }
                                d.count = gi.count();
                                d.damage = gi.damage();
                                d.seed = gi.seed;
                                d.filthy = gi.is_filthy();
                                if( gi.is_corpse() ) {
                                    if( gi.has_flag( flag_PULPED ) ) {
                                        d.corpse_flags |= 1;
                                    }
                                    if( gi.has_flag( flag_FIELD_DRESS ) ) {
                                        d.corpse_flags |= 2;
                                    }
                                    if( gi.has_flag( flag_FIELD_DRESS_FAILED ) ) {
                                        d.corpse_flags |= 4;
                                    }
                                    if( gi.has_flag( flag_QUARTERED ) ) {
                                        d.corpse_flags |= 8;
                                    }
                                    if( gi.has_flag( flag_SKINNED ) ) {
                                        d.corpse_flags |= 16;
                                    }
                                }
                                // DDA MP v4.0a-368: compact live state.
                                d.charges = static_cast<uint32_t>(
                                                std::max( 0, std::min( INT_MAX, gi.charges ) ) );
                                d.rot = to_turns<int>( gi.get_rot() );
                                d.active = gi.active ? 1 : 0;
                                d.uid = std::to_string( gi.uid().get_value() );
                                if( !gi.get_owner().is_null() ) {
                                    d.owner = gi.get_owner().str();
                                }
                                if( !gi.ammo_current().is_null() ) {
                                    d.ammo = gi.ammo_current().str();
                                    d.ammo_remaining = static_cast<uint32_t>(
                                                           std::max( 0, gi.ammo_remaining() ) );
                                }
                                mp_it.items.push_back( std::move( d ) );
                            }
                            if( !mp_it.items.empty() ) {
                                out.item_tiles.push_back( std::move( mp_it ) );
                            }
                        }
                        // DDA MP v3.9.1: stream the layer draws resolved + the
                        // skip-top fact for the seen-item case.
                        bool drawtop = true;
                        std::vector<cata_tiles::netplay_item_layer_draw> layers;
                        tilecontext->netplay_probe_item_layers( p, drawtop, layers );
                        for( const auto &d : layers ) {
                            if( t.item_layers.size() >= 255 ) {
                                break;
                            }
                            tile_item_layer l;
                            l.sprite = d.sprite;
                            l.variant = d.variant;
                            l.dx = static_cast<int8_t>( d.dx );
                            l.dy = static_cast<int8_t>( d.dy );
                            t.item_layers.push_back( l );
                        }
                        if( !drawtop ) {
                            t.flags |= 64;
                        }
                    }
                    }
                    // DDA MP v3.3: vehicle part on top of everything else.
                    // Mirrors cata_tiles::draw_vpart: display part of the tile,
                    // open/broken subtile and the 4-way rotation of the hull.
                    const optional_vpart_position ovp = here.veh_at( p );
                    if( static_cast<bool>( ovp ) ) {
                        const vehicle &veh = ovp->vehicle();
                        const vpart_display vd = veh.get_display_of_tile( ovp->mount_pos() );
                        if( !vd.id.is_null() ) {
                            t.vpart = vd.get_tileset_id();
                            t.vpart_sub = vd.is_open ? static_cast<uint8_t>( open_ )
                                          : vd.is_broken ? static_cast<uint8_t>( broken ) : 0;
                            t.vpart_rot =
                                static_cast<uint8_t>( angle_to_dir4( veh.face.dir() - 270_degrees ) );
                            // DDA MP v4.0a-251: the session avatar keeps its
                            // own vehicle-part memory on the host, so a car it
                            // walks away from is replayed as a dim memorized
                            // decoration instead of a live override.
                            if( npc_viewer != nullptr ) {
                                av_mem_for( *npc_viewer ).set_tile_decoration(
                                    here.get_abs( p ), t.vpart, t.vpart_sub, t.vpart_rot );
                            }
                            // Savegame-invisible detail the game still draws:
                            // a cargo part with items gets the highlight_item
                            // badge on the part tile (cata_tiles::draw_vpart).
                            if( vd.has_cargo ) {
                                t.flags |= 4;
                            }
                        }
                    }
                } else if( viewer == nullptr ) {
                    // Unseen: replay the host player's map memory the same way
                    // cata_tiles::get_terrain_memory_at family would. Only the
                    // host has this memory; an avatar client shows darkness
                    // instead (or its OWN memory, below).
                    mp_render_memory( u.get_memorized_tile( here.get_abs( p ) ), t );
                } else if( npc_viewer != nullptr ) {
                    // DDA MP v4.0a-2: unseen tiles replay the avatar's OWN
                    // host-stored memory (fresh tiles not yet seen stay dark).
                    const map_memory &mm = av_mem_for( *npc_viewer );
                    const memorized_tile &mt = mm.get_tile( here.get_abs( p ) );
                    const bool known = !mt.get_ter_id().empty() || !mt.get_dec_id().empty();
                    if( known ) {
                        mp_render_memory( mt, t );
                        t.light = static_cast<uint8_t>( static_cast<int>( lit_level::MEMORIZED ) );
                    }
                }
            }
            out.tiles.push_back( std::move( t ) );
        }
    }
    if( mp_netplay_diag_on() && mp_light_trace_this && !mp_light_trace.empty() ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_light_trace.log" ) ) {
            std::fputs( mp_light_trace.c_str(), f );
            std::fclose( f );
        }
        mp_light_trace.clear();
    }
    ++mp_light_trace_frame;
}

/* ------------------------------------------------------------------ */
/* snapshot builder                                                    */
/* ------------------------------------------------------------------ */

/* DDA MP v4.0a-378: one stable sprite variant seed per monster object. The
 * client cannot see the host's heap addresses, so the value travels in the
 * creature frame and both screens roll the same variant. */
static unsigned int mp_monster_sprite_seed( monster &mon )
{
    static unsigned int next_seed = 1;
    if( mon.mp_sprite_seed == 0 ) {
        mon.mp_sprite_seed = next_seed++;
    }
    return mon.mp_sprite_seed;
}

static bool mp_session_vehicle_pos( const npc &viewer, tripoint_bub_ms &out );
static void build_host_snapshot( snapshot &out, const tripoint_bub_ms &center,
                                 npc *viewer = nullptr )
{
    avatar &u = get_avatar();
    map &here = get_map();

#if defined(TILES)
    const bool prev_tiles = use_tiles;
    use_tiles = false;
#endif
    // Private render target, never refreshed on screen.
    catacurses::window win = catacurses::newwin( FRAMEH, FRAMEW, point( 0, 0 ) );

    // Terrain, furniture, traps, fields, ground items and vehicles: the same
    // pipeline the game's own ascii renderer uses (memory of unseen tiles
    // included). It also updates the visibility cache and map memory.
    here.draw( win, center );
    // DDA MP v4.0a-2: for a bound client's own POV, recast the LOS/light
    // caches from THAT avatar's position (build_map_cache only casts from
    // the host player) and recompute its visibility caches, so tiles, light
    // texels and critters follow its eyes instead of the host player's. The
    // engine's dirty flags re-cast for the host player on its own next draw.
    if( viewer != nullptr ) {
        here.build_map_cache_for( center.z(), false, *viewer );
        // map::draw (just above) marks unseen-but-remembered cells as MEMORIZED
        // in the shared visibility cache. update_visibility_cache() skips the
        // rebuild when its inputs did not change, so those markers used to leak
        // into the snapshot: the client then drew the whole frame from memory
        // (all-black light) instead of the avatar's own view.
        here.invalidate_visibility_cache();
        here.update_visibility_cache( center.z(), viewer );
    }
    if( mp_netplay_diag_on() ) {
        // Compact per-snapshot visibility histogram: shows whether the frame is
        // being mined from the avatar's view or from map memory.
        static int mp_snap_no = 0;
        ++mp_snap_no;
        if( mp_snap_no <= 40 || mp_snap_no % 20 == 0 ) {
            const auto &vc = here.get_cache_ref( center.z() ).visibility_cache;
            int hist[8] = {};
            for( int dy = 0; dy < FRAMEH; dy++ ) {
                for( int dx = 0; dx < FRAMEW; dx++ ) {
                    const tripoint_bub_ms p( center + tripoint_rel_ms( dx - FRAMEW / 2,
                                             dy - FRAMEH / 2, 0 ) );
                    if( here.inbounds( p ) ) {
                        ++hist[static_cast<int>( vc[p.x()][p.y()] )];
                    }
                }
            }
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                const int mp_vs = viewer != nullptr ? viewer->sight_max : -1;
                const int mp_vr = viewer != nullptr ? viewer->unimpaired_range() : -1;
                const int mp_vsl = viewer != nullptr ? ( viewer->in_sleep_state() ? 1 : 0 ) : -1;
                const int mp_vb = viewer != nullptr ? ( viewer->is_blind() ? 1 : 0 ) : -1;
                std::fprintf( f,
                              "snap #%d viewer=%d center=%d,%d raw=%d,%d sight=%d range=%d sleep=%d blind=%d ll 0=%d 1=%d 2=%d 3=%d 4=%d 5=%d 6=%d\n",
                              mp_snap_no, viewer != nullptr ? 1 : 0, center.x(), center.y(),
                              viewer != nullptr ? viewer->pos_bub().x() : -1,
                              viewer != nullptr ? viewer->pos_bub().y() : -1,
                              mp_vs, mp_vr, mp_vsl, mp_vb,
                              hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6] );
                std::fclose( f );
            }
        }
    }
#if defined(TILES)
    // DDA MP v3.7: encode the authoritative light texels now, right after
    // map::draw refreshed the visibility/light caches this snapshot reads,
    // so its texels and its lit_level byte describe the same turn state
    // (see mp_host_encode_light).
    mp_host_encode_light( here, center );
#endif

    // Critter overlay: map::draw does not render creatures; draw visible
    // monsters/NPCs over the freshly painted cells.
    const auto &viscache = here.get_cache_ref( center.z() ).visibility_cache;
    for( int dy = 0; dy < FRAMEH; dy++ ) {
        for( int dx = 0; dx < FRAMEW; dx++ ) {
            const tripoint_bub_ms p( center + tripoint_rel_ms( dx - FRAMEW / 2,
                                     dy - FRAMEH / 2, 0 ) );
            if( !here.inbounds( p ) ) {
                continue;
            }
            const lit_level ll = viscache[p.x()][p.y()];
            if( ll == lit_level::BLANK || ll == lit_level::DARK ||
                ll == lit_level::MEMORIZED ) {
                continue;
            }
            const Creature *cr = get_creature_tracker().creature_at( p );
            if( cr == nullptr ) {
                continue;
            }
            const std::string &sym = cr->symbol();
            if( sym.empty() ) {
                continue;
            }
            mvwputch( win, point( dx, dy ), cr->symbol_color(),
                      static_cast<int>( UTF8_getch( sym ) ) );
        }
    }
    // The avatar itself is not tracked as a critter.
    mvwputch( win, point( FRAMEW / 2, FRAMEH / 2 ), c_white, '@' );

    // DDA MP v4.0a-2: the avatar's own heard sounds ("Where is that noise
    // coming from?" markers) вЂ” computed on the host from the same event
    // queue the host player's "?" markers come from, but against the
    // avatar's ears and eyes. Painted straight into the ascii frame and
    // streamed as a per-cell overlay id for the tileset replay renderer
    // (applied right after mine_tiles built the sprite payload below);
    // positions are deterministic, so the marker does not jump between
    // snapshots while the sound stays pending.
    std::vector<std::pair<std::size_t, uint8_t>> av_tile_markers;
    if( viewer != nullptr ) {
        std::vector<tripoint_bub_ms> av_markers;
        sounds::process_avatar_markers( viewer, av_markers );
        for( const tripoint_bub_ms &mk : av_markers ) {
            const tripoint_rel_ms rel = mk - center;
            const int dx = rel.x() + FRAMEW / 2;
            const int dy = rel.y() + FRAMEH / 2;
            if( dx < 0 || dy < 0 || dx >= FRAMEW || dy >= FRAMEH ) {
                continue;
            }
            const int glyph = mk.z() > center.z() ? '^' : mk.z() < center.z() ? 'v' : '?';
            mvwputch( win, point( dx, dy ), c_yellow, glyph );
            const std::size_t frame_idx = static_cast<std::size_t>( dy ) * FRAMEW + dx;
            av_tile_markers.emplace_back( frame_idx, mk.z() > center.z() ? 2 :
                                          mk.z() < center.z() ? 3 : 1 );
        }
    }

    // Read back the character grid.
    out.width = FRAMEW;
    out.height = FRAMEH;
    out.cells.reserve( FRAMEW * FRAMEH );
    // DDA MP v4.0a-4: stream the frame's absolute world origin вЂ” the pivot
    // cell is the client avatar's own cell, so the streamed cell coordinates
    // change every step; random-weighted sprite variants seed off position,
    // and this offset keeps them stable per world tile.
    {
        const tripoint_abs_ms oabs = here.get_abs( center );
        out.has_origin = true;
        out.origin_x = oabs.raw().xy().x;
        out.origin_y = oabs.raw().xy().y;
        out.origin_z = center.z();
    }
#if defined(TILES)
    cata_cursesport::WINDOW *wraw = win.get<cata_cursesport::WINDOW>();
    for( int y = 0; y < FRAMEH; y++ ) {
        for( int x = 0; x < FRAMEW; x++ ) {
            cell c;
            const cata_cursesport::cursecell &raw = wraw->line[y].chars[x];
            c.glyph = static_cast<int>( UTF8_getch( raw.ch ) );
            c.color = static_cast<int>( raw.FG );
            out.cells.push_back( c );
        }
    }
#endif

#if defined(TILES)
    // Sprite layer for the client's tileset replay renderer (optional; the
    // ascii cells above remain the universal fallback). Built straight off of
    // the map/memory, independent of the ascii window above.
    if( tiles_replay_enabled() ) {
        mine_tiles( out, u, viewer, here, center );
        // DDA MP v4.0a-2: stamp the heard-sound overlay ids on top of the
        // freshly mined sprite payload.
        if( out.tiles.size() == out.cells.size() ) {
            for( const auto &mk : av_tile_markers ) {
                out.tiles[mk.first].marker = mk.second;
            }
        }
        // DDA MP v4.0a-248: vehicles in the whole visible range, not just the
        // 49x32 frame. The client draws them with the tileset vpart override;
        // without this a car outside the frame only appeared after pressing x
        // (which streams a frame centred on it).
        // DDA MP v4.0a-251: only currently visible cells get a live part; a
        // memorized/dark cell gets the viewer's remembered decoration instead
        // (the client stores it in its own map memory, so the renderer draws
        // it dim). Before this the whole +-60 square was emitted as live, so
        // cars appeared bright on cells the client only remembered.
        constexpr int MP_VEH_R = 60;
        if( viewer != nullptr ) {
            av_mem_for( *viewer ).prepare_region(
                here.get_abs( center + tripoint_rel_ms( -MP_VEH_R, -MP_VEH_R, 0 ) ),
                here.get_abs( center + tripoint_rel_ms( MP_VEH_R, MP_VEH_R, 0 ) ) );
        }
        const auto &mp_viscache = here.get_cache_ref( center.z() ).visibility_cache;
        int mp_live_parts = 0;
        int mp_mem_parts = 0;
        for( int dy = -MP_VEH_R; dy <= MP_VEH_R; dy++ ) {
            for( int dx = -MP_VEH_R; dx <= MP_VEH_R; dx++ ) {
                const tripoint_bub_ms p = center + tripoint_rel_ms( dx, dy, 0 );
                if( !here.inbounds( p ) ) {
                    continue;
                }
                const lit_level ll = mp_viscache[p.x()][p.y()];
                if( ll == lit_level::BLANK ) {
                    continue;
                }
                const tripoint_abs_ms ap = here.get_abs( p );
                snapshot::vehicle_part_frame f;
                f.ax = ap.x();
                f.ay = ap.y();
                f.az = ap.z();
                const bool centered = viewer != nullptr && p == viewer->pos_bub();
                if( ll == lit_level::LIT || ll == lit_level::LOW || centered ) {
                    const optional_vpart_position ovp = here.veh_at( p );
                    if( !ovp ) {
                        continue;
                    }
                    const vehicle &veh = ovp->vehicle();
                    const vpart_display vd = veh.get_display_of_tile( ovp->mount_pos() );
                    if( vd.id.is_null() ) {
                        continue;
                    }
                    f.id = "vp_" + vd.id.str();
                    f.variant = vd.variant.id;
                    f.sub = vd.is_open ? 1 : vd.is_broken ? 2 : 0;
                    f.rot = static_cast<uint8_t>( angle_to_dir4( veh.face.dir() - 270_degrees ) );
                    ++mp_live_parts;
                } else {
                    if( viewer == nullptr ) {
                        continue;
                    }
                    const memorized_tile &mt = av_mem_for( *viewer ).get_tile( ap );
                    const std::string &dec = mt.get_dec_id();
                    if( !string_starts_with( dec, "vp_" ) ) {
                        continue;
                    }
                    // Tileset id already carries the variant ("vp_id#variant").
                    f.id = dec;
                    f.sub = static_cast<uint8_t>( mt.get_dec_subtile() );
                    f.rot = static_cast<uint8_t>( mt.get_dec_rotation() );
                    f.memory = true;
                    ++mp_mem_parts;
                }
                out.vehicle_parts.push_back( std::move( f ) );
            }
        }
        if( netplay::mp_diag_enabled() ) {
            static int mp_veh_log = 0;
            if( mp_veh_log < 5 ) {
                ++mp_veh_log;
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "vehlist center=%d,%d n=%d live=%d mem=%d\n",
                                  center.x(), center.y(),
                                  static_cast<int>( out.vehicle_parts.size() ),
                                  mp_live_parts, mp_mem_parts );
                    std::fclose( f );
                }
            }
        }
    }
#endif

    // Restore the tiles renderer before the window is destructed (RAII).
#if defined(TILES)
    use_tiles = prev_tiles;
#endif

    out.status_line = status_line_for( u );
    // DDA MP v4.2: the client's native renderer derives light and the clock
    // from the same world state, so ship the host's clock and weather.
    out.has_time = true;
    out.turn = to_turn<int>( calendar::turn );
    out.weather = get_weather().weather_id.str();
    // DDA MP v4.0a-252: Character::store does not save `facing`, so the mirror
    // sprite kept looking right while its owner walked left. Stream it.
    out.avatar_facing = static_cast<uint8_t>( viewer != nullptr ? viewer->facing : u.facing );
    out.avatar_controlling = viewer != nullptr ? viewer->controlling_vehicle :
                             u.controlling_vehicle;
    {
        const Character *mp_oxy = viewer != nullptr ?
                                  static_cast<const Character *>( viewer ) :
                                  static_cast<const Character *>( &u );
        out.oxygen = mp_oxy->oxygen;
        out.oxygen_max = mp_oxy->get_oxygen_max();
    }
    // DDA MP v4.0a-298: ship the full vehicle under the avatar so the client
    // can rebuild it as a real object for native veh_interact.
    out.vehicle_json.clear();
    out.veh_ax = out.veh_ay = out.veh_az = 0;
    out.has_vehicle_info = viewer != nullptr;
    if( viewer != nullptr ) {
        tripoint_bub_ms mp_veh_pos = viewer->pos_bub();
        mp_session_vehicle_pos( *viewer, mp_veh_pos );
        if( const optional_vpart_position mp_veh = here.veh_at( mp_veh_pos ) ) {
            std::ostringstream mp_vos;
            JsonOut mp_vjo( mp_vos );
            mp_veh->vehicle().serialize( mp_vjo );
            out.vehicle_json = mp_vos.str();
            const tripoint_abs_ms mp_vabs = mp_veh->vehicle().pos_abs();
            out.veh_ax = mp_vabs.x();
            out.veh_ay = mp_vabs.y();
            out.veh_az = mp_vabs.z();
        }
    }
    // DDA MP v4.0a-263: host-side vehicle sidebar values. The client mirror
    // has no vehicle object, so the stock vehicle widgets would stay empty.
    out.has_vehicle_status = false;
    if( viewer != nullptr && viewer->in_vehicle ) {
        if( const optional_vpart_position mp_veh = here.veh_at( viewer->pos_bub() ) ) {
            out.has_vehicle_status = true;
            out.veh_azimuth = display::vehicle_azimuth_text( *viewer );
            const std::pair<std::string, nc_color> mp_cruise =
                display::vehicle_cruise_text_color( *viewer );
            out.veh_cruise = mp_cruise.first;
            out.veh_cruise_color = static_cast<uint8_t>(
                                       netplay::inv_color_index( mp_cruise.second ) );
            const std::pair<std::string, nc_color> mp_fuel =
                display::vehicle_fuel_percent_text_color( *viewer );
            out.veh_fuel = mp_fuel.first;
            out.veh_fuel_color = static_cast<uint8_t>(
                                     netplay::inv_color_index( mp_fuel.second ) );
            const std::pair<std::string, nc_color> mp_battery =
                display::vehicle_battery_percent_text_color( *viewer );
            out.veh_battery = mp_battery.first;
            out.veh_battery_color = static_cast<uint8_t>(
                                        netplay::inv_color_index( mp_battery.second ) );
            out.veh_tracking_on = mp_veh->vehicle().tracking_on;
            out.veh_has_horn = mp_veh->vehicle().has_part( "HORN" );
            out.veh_has_indicator = false;
            if( viewer->controlling_vehicle &&
                get_option<bool>( "VEHICLE_DIR_INDICATOR" ) ) {
                // DDA MP v4.0a-278: game::get_veh_dir_indicator_location puts
                // its "cursor" 10 tiles along dir_vec()/face_vec() from the
                // avatar. The mirror has no vehicle, so stream both offsets.
                const vehicle &mp_dirveh = mp_veh->vehicle();
                const rl_vec2d mp_next = mp_dirveh.dir_vec();
                const rl_vec2d mp_face = mp_dirveh.face_vec();
                const float mp_r = 10.0f;
                out.veh_indicator_next_dx = static_cast<int>( mp_r * mp_next.x );
                out.veh_indicator_next_dy = static_cast<int>( mp_r * mp_next.y );
                out.veh_indicator_face_dx = static_cast<int>( mp_r * mp_face.x );
                out.veh_indicator_face_dy = static_cast<int>( mp_r * mp_face.y );
                out.veh_has_indicator = true;
            }
        }
    }
    // DDA MP v4.2: raw creature state for the native renderer. Only what the
    // session avatar can see (or everything for a watcher), and within the
    // visible range (the client sidebar list and compass show creatures well
    // beyond the streamed tile frame, exactly like the host).
    Character &mp_hash_viewer = viewer != nullptr ?
                                static_cast<Character &>( *viewer ) :
                                static_cast<Character &>( u );
    auto mp_in_frame = [&]( const tripoint_bub_ms & p ) {
        const tripoint_rel_ms rel = p - center;
        return std::abs( rel.x() ) <= 60 && std::abs( rel.y() ) <= 60;
    };
    for( monster &mon : g->all_monsters() ) {
        // DDA MP v4.0a-378: give every monster a stable sprite variant seed
        // before the visibility filter (see mp_monster_sprite_seed).
        mp_monster_sprite_seed( mon );
        if( mon.is_dead_state() || mon.type == nullptr ||
            !here.inbounds( mon.pos_bub() ) ||
            !mp_in_frame( mon.pos_bub() ) ) {
            continue;
        }
        if( viewer != nullptr && !viewer->sees( here, mon.pos_bub() ) ) {
            continue;
        }
        std::ostringstream os;
        JsonOut js( os );
        mon.serialize( js );
        const tripoint_abs_ms ap = mon.pos_abs();
        snapshot::creature_frame cf;
        cf.kind = 0;
        cf.ax = ap.x();
        cf.ay = ap.y();
        cf.az = ap.z();
        cf.facing = static_cast<uint8_t>( mon.facing );
        cf.type = mon.type->id.str();
        cf.hp = mon.get_hp();
        cf.id = 0;
        cf.attitude = static_cast<uint8_t>( mon.attitude_to( mp_hash_viewer ) );
        cf.seed = mon.mp_sprite_seed;
        cf.json = os.str();
        out.creatures.push_back( std::move( cf ) );
    }
    for( npc &guy : g->all_npcs() ) {
        if( &guy == viewer || !here.inbounds( guy.pos_bub() ) ||
            !mp_in_frame( guy.pos_bub() ) ) {
            continue;
        }
        if( viewer != nullptr && !viewer->sees( here, guy.pos_bub() ) ) {
            continue;
        }
        std::ostringstream os;
        JsonOut js( os );
        guy.serialize( js );
        const tripoint_abs_ms ap = guy.pos_abs();
        snapshot::creature_frame cf;
        cf.kind = 1;
        cf.ax = ap.x();
        cf.ay = ap.y();
        cf.az = ap.z();
        cf.facing = static_cast<uint8_t>( guy.facing );
        cf.type = "npc";
        cf.hp = guy.get_hp();
        cf.id = static_cast<int>( guy.getID().get_value() );
        cf.attitude = static_cast<uint8_t>( guy.attitude_to( mp_hash_viewer ) );
        cf.json = os.str();
        out.creatures.push_back( std::move( cf ) );
    }
    // DDA MP v4.2: the host player's own avatar is not in the NPC list or the
    // creature tracker, so ship it separately as kind 2 for the client's
    // native renderer.
    if( here.inbounds( u.pos_bub() ) && mp_in_frame( u.pos_bub() ) &&
        ( viewer == nullptr || viewer->sees( here, u.pos_bub() ) ) ) {
        std::ostringstream os;
        JsonOut js( os );
        u.serialize( js );
        const tripoint_abs_ms ap = u.pos_abs();
        snapshot::creature_frame cf;
        cf.kind = 2;
        cf.ax = ap.x();
        cf.ay = ap.y();
        cf.az = ap.z();
        cf.facing = static_cast<uint8_t>( u.facing );
        cf.type = "avatar";
        cf.hp = u.get_hp();
        cf.id = static_cast<int>( u.getID().get_value() );
        cf.attitude = 0;
        cf.json = os.str();
        out.creatures.push_back( std::move( cf ) );
    }
}

/* DDA MP v4.0a-372: canonical checksum of the visible mirror frame. The
 * client recomputes the same hash from its applied map; a mismatch means the
 * mirror lost/altered terrain, furniture, traps, fields or ground items. */
static void mp_hash_bytes( uint64_t &h, const void *data, size_t n )
{
    const unsigned char *p = static_cast<const unsigned char *>( data );
    for( size_t i = 0; i < n; ++i ) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
}

static void mp_hash_str( uint64_t &h, const std::string &s )
{
    mp_hash_bytes( h, s.data(), s.size() );
    h ^= 0x1f;
    h *= 1099511628211ULL;
}

static void mp_hash_u64( uint64_t &h, uint64_t v )
{
    for( int i = 0; i < 8; ++i ) {
        h ^= static_cast<unsigned char>( ( v >> ( i * 8 ) ) & 0xFF );
        h *= 1099511628211ULL;
    }
}

static bool mp_hash_cell_visible( const tile_cell &t )
{
    const int ll = static_cast<int>( t.light );
    return ll != static_cast<int>( lit_level::BLANK ) &&
           ll != static_cast<int>( lit_level::DARK ) &&
           ll != static_cast<int>( lit_level::MEMORIZED );
}

static std::string mp_hash_item_key( const snapshot::item_desc &d )
{
    return string_format( "%s|%d|%d|%u|%d|%d|%s",
                          d.type.c_str(), d.count, d.damage, d.charges,
                          d.rot, d.active ? 1 : 0, d.uid.c_str() );
}

static std::string mp_hash_field_key( const snapshot::field_desc &d )
{
    return string_format( "%s|%d", d.type.c_str(), static_cast<int>( d.intensity ) );
}

static std::string mp_hash_vpart_key( const snapshot::vehicle_part_frame &vp )
{
    return string_format( "%d|%d|%d|%s|%s|%d|%d|%d",
                          vp.ax, vp.ay, vp.az, vp.id.c_str(), vp.variant.c_str(),
                          static_cast<int>( vp.sub ), static_cast<int>( vp.rot ),
                          vp.memory ? 1 : 0 );
}

static uint64_t mp_compute_snapshot_mirror_hash( const snapshot &snap )
{
    if( snap.width <= 0 || snap.height <= 0 ||
        snap.tiles.size() != static_cast<size_t>( snap.width ) * snap.height ) {
        return 0;
    }
    std::map<int, std::vector<std::string>> fields_by_cell;
    for( const snapshot::field_tile &ft : snap.field_tiles ) {
        auto &vec = fields_by_cell[ft.index];
        for( const snapshot::field_desc &fd : ft.fields ) {
            vec.push_back( mp_hash_field_key( fd ) );
        }
    }
    std::map<int, std::vector<std::string>> items_by_cell;
    for( const snapshot::item_tile &it : snap.item_tiles ) {
        auto &vec = items_by_cell[it.index];
        for( const snapshot::item_desc &d : it.items ) {
            vec.push_back( mp_hash_item_key( d ) );
        }
    }
    for( auto &kv : fields_by_cell ) {
        std::sort( kv.second.begin(), kv.second.end() );
    }
    for( auto &kv : items_by_cell ) {
        std::sort( kv.second.begin(), kv.second.end() );
    }
    uint64_t h = 1469598103934665603ULL;
    mp_hash_u64( h, static_cast<uint64_t>( snap.origin_x ) );
    mp_hash_u64( h, static_cast<uint64_t>( snap.origin_y ) );
    mp_hash_u64( h, static_cast<uint64_t>( snap.origin_z ) );
    for( int i = 0; i < snap.width * snap.height; ++i ) {
        const tile_cell &t = snap.tiles[static_cast<size_t>( i )];
        if( !mp_hash_cell_visible( t ) ) {
            continue;
        }
        mp_hash_u64( h, static_cast<uint64_t>( i ) );
        mp_hash_str( h, t.ter );
        std::string furn = t.furn;
        if( furn.rfind( "vp_", 0 ) == 0 ) {
            furn.clear();  // vehicle parts are not mirrored as furniture
        }
        mp_hash_str( h, furn );
        mp_hash_str( h, t.trap );
        mp_hash_str( h, t.vpart );
        const auto fit = fields_by_cell.find( i );
        if( fit != fields_by_cell.end() ) {
            for( const std::string &key : fit->second ) {
                mp_hash_str( h, key );
            }
        }
        const auto iit = items_by_cell.find( i );
        if( iit != items_by_cell.end() ) {
            for( const std::string &key : iit->second ) {
                mp_hash_str( h, key );
            }
        }
        mp_hash_u64( h, 0xFFFFFFFFu );
    }
    for( const snapshot::creature_frame &cf : snap.creatures ) {
        if( cf.kind == 2 ) {
            continue;  // host avatar is rendered from tile cells; not hashed
        }
        mp_hash_u64( h, cf.kind );
        mp_hash_u64( h, static_cast<uint64_t>( cf.ax ) );
        mp_hash_u64( h, static_cast<uint64_t>( cf.ay ) );
        mp_hash_u64( h, static_cast<uint64_t>( cf.az ) );
        mp_hash_str( h, cf.type );
        mp_hash_u64( h, static_cast<uint64_t>( cf.hp ) );
        mp_hash_u64( h, cf.attitude );
        mp_hash_u64( h, cf.facing );
    }
    std::vector<std::string> vparts;
    for( const snapshot::vehicle_part_frame &vp : snap.vehicle_parts ) {
        vparts.push_back( mp_hash_vpart_key( vp ) );
    }
    std::sort( vparts.begin(), vparts.end() );
    for( const std::string &key : vparts ) {
        mp_hash_str( h, key );
    }
    mp_hash_str( h, snap.vehicle_json );
    return h;
}

/* DDA MP v4.0a-2: one snapshot per client session, centered on that
 * client's own avatar (the host player's view when the session has no
 * bound avatar). The frame is always FRAMEW*FRAMEH around the center, so
 * the wire format and the client's renderer need no changes: the client's
 * avatar simply stays painted at the frame's exact center. */
static std::vector<mission *> &session_missions_for( npc &av );
static void rebuild_session_missions( npc &av );
static void clear_session_missions_for( int npc_id );

namespace {
/* registry helpers are defined in the avatar-registry section below */
shared_ptr_fast<npc> av_find_npc( int npc_id );
bool av_npc_alive( const shared_ptr_fast<npc> &p );
}
/* session id -> the npc id of the avatar that session drives (see the
 * avatar-registry section; main thread only) */
static std::map<int, int> av_sid_to_npc;
/* DDA MP v4.0a-247: the session whose vanilla action is executing right now.
 * A host UI called from that action is sent to this client instead of being
 * shown on the host. */
static int mp_prompt_sid = 0;
struct mp_prompt_scope {
    int prev;
    explicit mp_prompt_scope( int sid ) : prev( mp_prompt_sid ) {
        mp_prompt_sid = sid;
    }
    ~mp_prompt_scope() {
        mp_prompt_sid = prev;
    }
    mp_prompt_scope( const mp_prompt_scope & ) = delete;
    mp_prompt_scope &operator=( const mp_prompt_scope & ) = delete;
};

int host_prompt_owner()
{
    return mp_prompt_sid;
}
/* DDA MP v4.0a-216: sessions already told that their avatar died. Cleared on
 * every bind, so a respawned character gets its own death notice. */
static std::map<int, bool> av_death_notified;
/* DDA MP v4.0a-215: last known speed of a session avatar. The NPC is briefly
 * unresolvable while the host's bubble is anchored on another session, and
 * the per-turn pool must still refill or that client can never act again. */
static std::map<int, int> av_speed_cache;
/* DDA MP v4.0a-218: a session avatar is repairing a vehicle part; log the
 * completion for the automated test. */
static std::map<int, bool> av_repair_pending;
/* DDA MP v4.0a-380: a session avatar started a construction at this tile; log
 * the final terrain/furniture for the automated test. */
static std::map<int, tripoint_bub_ms> av_construct_pending;
/* DDA MP v4.0a-152: wall clock of the current turn round. A client that has
 * not given an order within the grace window is treated as passing, so an
 * idle player can never freeze the host forever. */
static std::chrono::steady_clock::time_point mp_round_start =
    std::chrono::steady_clock::now();
/* DDA MP v4.0a-157: the host gave input (acted or pressed a key) in this
 * round. Reset after every world turn. */
static bool mp_host_input_done = false;
/* DDA MP v4.0a-18: per-session item locations matching the last INVENTORY
 * payload row order. Client actions reference a row index; only the host
 * main thread rebuilds/consumes this map. */
static std::map<int, std::vector<item_location>> av_inv_nodes;
static std::map<int, int> av_inv_gen;
/* DDA MP v4.0a-90: ground rows for the client pickup selector. The rows are
 * described by absolute tile + itype id, not item_location: the listing can sit
 * on the client for a while while the host's bubble is somewhere else, and a
 * stored item_location would be invalidated by the submap unload. */
struct av_pick_row {
    tripoint_abs_ms pos;
    std::string type;
    /// DDA MP v4.0a-307: stable runtime item id. Distinguishes two items of
    /// the same type on one tile (damage/charges/contents may differ).
    int64_t uid = 0;
};
static std::map<int, std::vector<av_pick_row>> av_pick_nodes;
static std::map<int, int> av_pick_gen;
/* DDA MP v4.0a-97: generation of the pending "which tile?" question per session. */
static std::map<int, int> av_pick_tile_gen;
/* DDA MP v4.0a-318: tile offset the session's vehicle interact menu was built
 * at, relative to the session avatar. {} means the avatar's own tile. Vehicle
 * menu rows (examine/workbench/faucet/tool) return to this tile. */
static std::map<int, point> av_vehicle_menu_off;

/* DDA MP v4.0a-325: while a session has a vehicle interact menu open on an
 * adjacent tile, stream that vehicle instead of the one under the avatar. */
static bool mp_session_vehicle_pos( const npc &viewer, tripoint_bub_ms &out )
{
    const int npc_id = viewer.getID().get_value();
    for( const auto &entry : av_sid_to_npc ) {
        if( entry.second != npc_id ) {
            continue;
        }
        const auto off_it = av_vehicle_menu_off.find( entry.first );
        if( off_it != av_vehicle_menu_off.end() ) {
            out = viewer.pos_bub() +
                  tripoint_rel_ms( off_it->second.x, off_it->second.y, 0 );
            return true;
        }
        break;
    }
    return false;
}

/* the living avatar npc a session is bound to, or nullptr */
static npc *av_session_npc( int sid )
{
    const auto it = av_sid_to_npc.find( sid );
    if( it != av_sid_to_npc.end() ) {
        shared_ptr_fast<npc> npc_ptr = av_find_npc( it->second );
        if( npc_ptr && av_npc_alive( npc_ptr ) ) {
            return npc_ptr.get();
        }
        // DDA MP v4.0a-215: inside the host's reality bubble the avatar lives
        // in the creature tracker and temporarily leaves the overmap buffer.
        if( npc *raw = g->critter_by_id<npc>( character_id( it->second ) ) ) {
            if( !raw->is_dead() ) {
                return raw;
            }
        }
    }
    return nullptr;
}

/* DDA MP v4.0a-142: the region manager needs the same binding without
 * reaching into the static table; main thread only. */
npc *host_session_avatar_npc( int sid )
{
    return av_session_npc( sid );
}

/// DDA MP v4.0a-176: true when `cr` is a player character (the host avatar or
/// a session avatar), as opposed to a common NPC or a monster.
static bool mp_is_player_creature( const Creature *cr )
{
    if( cr == nullptr ) {
        return false;
    }
    if( cr->is_avatar() ) {
        return true;
    }
    for( int sid : host_session_ids() ) {
        if( av_session_npc( sid ) == cr ) {
            return true;
        }
    }
    return false;
}

// Defined with the co-op assistance block below; used by the key handler.
static bool mp_helpable_activity( const player_activity &act );
static std::string mp_help_activity_msgid( const player_activity &act );
static void mp_register_help( Character &helper, Character &target );

/* DDA MP v4.0a-166: one session event line. When the message came from a
 * translated template it carries the untranslated msgid plus the msgid-language
 * instance; the client re-formats the line with its own catalog (see
 * netplay::format_event_text). */
static void host_relay_event_text( int sid, const std::string &text, int msg_type,
                                   const std::string &msgid, const std::string &instance )
{
    if( msgid.empty() ) {
        netplay::host_send_event_to_sid( sid, text, msg_type );
        return;
    }
    std::string payload;
    payload.reserve( msgid.size() + instance.size() + 2 );
    payload += '\x03';
    payload += msgid;
    payload += '\x1f';
    payload += instance;
    netplay::host_send_event_to_sid( sid, payload, msg_type );
}

bool host_route_bubble_message( const std::string &text, int msg_type )
{
    if( !host_is_running() ) {
        return false;
    }
    const map *here = current_bubble_context().here;
    if( here == nullptr ) {
        return false;
    }
    const int sid = host_session_for_region_map( here );
    if( sid <= 0 ) {
        // The host's own bubble (or a map no session owns): keep it local.
        return false;
    }
    std::string msgid;
    std::string instance;
    if( capture_msgid_for( text, msgid, instance ) ) {
        host_relay_event_text( sid, text, msg_type, msgid, instance );
    } else {
        host_relay_event_text( sid, text, msg_type, std::string(), std::string() );
    }
    return true;
}

void host_relay_sees_message( const tripoint_bub_ms &target, const std::string &text,
                              int msg_type, const std::string &msgid,
                              const std::string &instance )
{
    if( !host_is_running() ) {
        return;
    }
    const map &here = get_map();
    if( !here.inbounds( target ) ) {
        return;
    }
    for( int sid : host_session_ids() ) {
        npc *av = av_session_npc( sid );
        if( av != nullptr && here.inbounds( av->pos_bub() ) &&
            av->sees( here, target ) ) {
            host_relay_event_text( sid, text, msg_type, msgid, instance );
        }
    }
}

void host_relay_sees_message( const Creature &target, const std::string &text, int msg_type,
                              const std::string &msgid, const std::string &instance )
{
    if( !host_is_running() ) {
        return;
    }
    const map &here = get_map();
    for( int sid : host_session_ids() ) {
        npc *av = av_session_npc( sid );
        if( av != nullptr && here.inbounds( av->pos_bub() ) &&
            av->sees( here, target ) ) {
            host_relay_event_text( sid, text, msg_type, msgid, instance );
        }
    }
}

static tripoint_bub_ms av_session_center( int sid )
{
    if( npc *n = av_session_npc( sid ) ) {
        return n->pos_bub();
    }
    return get_avatar().pos_bub();
}

bool is_session_avatar( const npc &who )
{
    return who.get_unique_id().rfind( "netplay_avatar:", 0 ) == 0;
}

bool host_relay_character_message( const Character *who, const std::string &text,
                                   int msg_type, const std::string &msgid,
                                   const std::string &instance )
{
    if( who == nullptr || !who->is_npc() || !host_is_running() ) {
        return false;
    }
    for( const auto &entry : av_sid_to_npc ) {
        if( av_session_npc( entry.first ) == who ) {
            host_relay_event_text( entry.first, text, msg_type, msgid, instance );
            return true;
        }
    }
    return false;
}

/* DDA MP v4.0a-264: same vehicle-light sight bonus game::calc_driving_offset
 * uses on the host, so the client's forward camera offset matches it. */
static int mp_driving_lumi( vehicle &veh )
{
    float veh_luminance = 0.0f;
    float iteration = 1.0f;
    for( const vehicle_part *pt : veh.lights() ) {
        const vpart_info &vp = pt->info();
        if( vp.has_flag( VPFLAG_CONE_LIGHT ) || vp.has_flag( VPFLAG_WIDE_CONE_LIGHT ) ) {
            veh_luminance += vp.bonus / iteration;
            iteration = iteration * 1.1f;
        }
    }
    return LIGHT_RANGE( ( veh_luminance * 3 ) );
}

/* DDA MP v4.0a-264: game::calc_driving_offset shifts the host camera ahead of
 * the vehicle. The client only renders the streamed frame, so the host has to
 * do the same shift and send it as snap.view_dx/dy; the client already places
 * the mirror avatar at origin - view. The frame is FRAMEW x FRAMEH, so the
 * host window size in the stock function maps to these constants. */
static point mp_driving_view_offset( npc &viewer, vehicle &veh )
{
    map &here = get_map();
    if( !get_option<bool>( "DRIVING_VIEW_OFFSET" ) ) {
        return point::zero;
    }
    const int g_light_level = static_cast<int>( g->light_level( viewer.posz() ) );
    const int light_sight_range = viewer.sight_range( g_light_level );
    const int sight = std::max( mp_driving_lumi( veh ), light_sight_range );

    static const int border_range = 2;
    const point max_offset( ( FRAMEW + 1 ) / 2 - border_range - 1,
                            ( FRAMEH + 1 ) / 2 - border_range - 1 );

    static const float min_offset_vel = 1 * vehicles::vmiph_per_tile;
    const float max_offset_vel = std::min( max_offset.y, max_offset.x ) *
                                 vehicles::vmiph_per_tile;
    float velocity = veh.velocity;
    rl_vec2d offset = veh.move_vec();
    if( !veh.skidding && veh.player_in_control( here, viewer ) &&
        std::abs( veh.cruise_velocity - veh.velocity ) < 7 * vehicles::vmiph_per_tile ) {
        offset = veh.face_vec();
        velocity = veh.cruise_velocity;
    }
    const float rel_offset = inverse_lerp( min_offset_vel, max_offset_vel, velocity );
    if( std::fabs( offset.x ) > std::fabs( offset.y ) && std::fabs( offset.x ) > 0.2 ) {
        offset.y /= std::fabs( offset.x );
        offset.x = ( offset.x > 0 ) ? +1 : -1;
    } else if( std::fabs( offset.y ) > 0.2 ) {
        offset.x /= std::fabs( offset.y );
        offset.y = offset.y > 0 ? +1 : -1;
    }
    offset.x *= rel_offset;
    offset.y *= rel_offset;
    offset.x *= max_offset.x;
    offset.y *= max_offset.y;

    const point maxoff( ( sight * 2 + 1 - FRAMEW ) / 2,
                        ( sight * 2 + 1 - FRAMEH ) / 2 );
    if( maxoff.x <= 0 ) {
        offset.x = 0;
    } else if( offset.x > 0 && offset.x > maxoff.x ) {
        offset.x = maxoff.x;
    } else if( offset.x < 0 && -offset.x > maxoff.x ) {
        offset.x = -maxoff.x;
    }
    if( maxoff.y <= 0 ) {
        offset.y = 0;
    } else if( offset.y > 0 && offset.y > maxoff.y ) {
        offset.y = maxoff.y;
    } else if( offset.y < 0 && -offset.y > maxoff.y ) {
        offset.y = -maxoff.y;
    }
    return point( static_cast<int>( offset.x ), static_cast<int>( offset.y ) );
}

/* DDA MP v4.0a-280: the host does not recalculate the driving camera on an
 * input key - game::calc_driving_offset() runs when the vehicle is actually
 * displaced (map::displace_vehicle) and, only if an offset already exists, at
 * the end of a turn. Recomputing it on every streamed frame made the client's
 * camera jump forward as soon as UP changed cruise_velocity, before the car
 * moved. Keep per-session state and update only on displacement / a new turn. */
struct mp_drive_view_state {
    bool valid = false;
    tripoint_abs_ms last_pos;
    int last_turn = -1;
    point offset;
};
static std::map<int, mp_drive_view_state> av_drive_view_state;

static point mp_step_drive_offset( const point &cur, const point &target )
{
    const auto step = []( int c, int t ) {
        if( std::abs( t - c ) > 1 ) {
            return c + ( t > c ? 1 : -1 );
        }
        return t;
    };
    return point( step( cur.x, target.x ), step( cur.y, target.y ) );
}

static void av_send_session_picture( int sid, const tripoint_bub_ms &center_in,
                                     npc *viewer = nullptr )
{
    map &here = get_map();
    tripoint_bub_ms center = center_in;
    int view_dx = 0;
    int view_dy = 0;
    bool mp_look_view = false;
    // DDA MP v4.0a-232: while the client is looking/aiming its cursor is the
    // camera: centre the frame on avatar + the offset it requested. No
    // clamping - cells outside the bubble simply stay blank, and the offset
    // travels with the frame so the client's reticle stays exact.
    if( viewer != nullptr && center == viewer->pos_bub() ) {
        const point off = netplay::host_snapshot_view( sid );
        const int offz = netplay::host_snapshot_view_z( sid );
        if( off.x != 0 || off.y != 0 || offz != 0 ) {
            center += tripoint_rel_ms( off.x, off.y, offz );
            view_dx = off.x;
            view_dy = off.y;
            mp_look_view = true;
        } else if( viewer->in_vehicle ) {
            // DDA MP v4.0a-264/280: driving view offset (camera looks ahead).
            // Update it only when the host would: after the vehicle actually
            // moves, or at a new turn when an offset is already active. A
            // cruise change alone (UP/DOWN) must not shift the camera.
            if( const optional_vpart_position vp = here.veh_at( viewer->pos_bub() ) ) {
                vehicle &veh = vp->vehicle();
                mp_drive_view_state &st = av_drive_view_state[sid];
                const tripoint_abs_ms vpos = veh.pos_abs();
                const int turn_now = to_turn<int>( calendar::turn );
                const bool moved = !st.valid || vpos != st.last_pos;
                const bool new_turn = !st.valid || turn_now != st.last_turn;
                const bool offset_active = st.offset.x != 0 || st.offset.y != 0;
                if( moved ) {
                    st.offset = ( viewer->controlling_vehicle || offset_active ) ?
                                mp_driving_view_offset( *viewer, veh ) : point::zero;
                } else if( offset_active && new_turn ) {
                    // game::calc_driving_offset runs once after a turn only
                    // when an offset exists; it steps at most one tile.
                    st.offset = mp_step_drive_offset(
                                    st.offset, mp_driving_view_offset( *viewer, veh ) );
                }
                st.valid = true;
                st.last_pos = vpos;
                st.last_turn = turn_now;
                if( st.offset.x != 0 || st.offset.y != 0 ) {
                    center += tripoint_rel_ms( st.offset.x, st.offset.y, 0 );
                    view_dx = st.offset.x;
                    view_dy = st.offset.y;
                }
            } else {
                av_drive_view_state.erase( sid );
            }
        } else {
            av_drive_view_state.erase( sid );
        }
    }
    if( !here.inbounds( center ) ) {
        return;
    }
    snapshot snap;
    snap.view_dx = view_dx;
    snap.view_dy = view_dy;
    const auto mp_build_t0 = std::chrono::steady_clock::now();
    build_host_snapshot( snap, center, viewer );
    snap.mirror_hash = mp_compute_snapshot_mirror_hash( snap );
    if( mp_look_view ) {
        // The host hides the driving direction cursor while looking around;
        // the streamed offsets are relative to the avatar and would otherwise
        // draw the marker in the scrolled view.
        snap.veh_has_indicator = false;
    }
    const long long mp_build_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - mp_build_t0 ).count();
    if( netplay::mp_diag_enabled() ) {
        const long long wms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::system_clock::now().time_since_epoch() ).count();
        const tripoint_bub_ms vp = viewer != nullptr ? viewer->pos_bub() : get_avatar().pos_bub();
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "srv snap wms=%lld sid=%d center=%d,%d viewer=%d,%d build=%lldms\n",
                          wms, sid, center.x(), center.y(), vp.x(), vp.y(), mp_build_ms );
            std::fclose( f );
        }
    }
    netplay::host_send_snapshot_to_sid( sid, snap );
    // DDA MP v4.0a-262: once per second, record the controlled vehicle's
    // actual movement after the world turn (pldrive only sets cruise_velocity;
    // the position/velocity in the key-handler line are pre-move).
    if( viewer != nullptr && viewer->controlling_vehicle ) {
        static auto mp_veh_last = std::chrono::steady_clock::now() - std::chrono::seconds( 5 );
        const auto mp_veh_now = std::chrono::steady_clock::now();
        if( mp_veh_now - mp_veh_last >= std::chrono::seconds( 1 ) ) {
            mp_veh_last = mp_veh_now;
            map &mp_veh_here = get_map();
            if( const optional_vpart_position vp = mp_veh_here.veh_at( viewer->pos_bub() ) ) {
                mp_ctrl_log( string_format(
                                 "turn veh=%d,%d vel=%d cruise=%d av=%d,%d engine=%d",
                                 vp->vehicle().pos_abs().x(), vp->vehicle().pos_abs().y(),
                                 vp->vehicle().velocity, vp->vehicle().cruise_velocity,
                                 viewer->pos_bub().x(), viewer->pos_bub().y(),
                                 vp->vehicle().engine_on ? 1 : 0 ) );
            }
        }
    }
}

/* DDA MP v4.0a-223: a session that is sleeping, busy with an activity,
 * helping or in long wait gives no input by design; the heartbeat must not
 * ping it. A dead avatar is waiting for the respawn screen, and a session
 * that has not bound an avatar yet is still in its own bind exchange. */
static bool mp_session_heartbeat_busy( int sid )
{
    // Local id: the file-level effect_sleep lives in a later anonymous
    // namespace block, after this tick function.
    static const efftype_id effect_sleep_id( "sleep" );
    if( netplay::host_session_afk( sid ) ) {
        return true;
    }
    const npc *av = av_session_npc( sid );
    if( av == nullptr || av->is_dead() ) {
        // NOTE (v4.0a-226): a session without a bound avatar is not pinged;
        // its socket can linger until TCP closes it. Accepted for host + 1
        // client. A dead avatar is waiting for the respawn screen.
        return true;
    }
    if( av->has_effect( effect_sleep_id ) || !av->activity.is_null() ) {
        return true;
    }
    return netplay::is_helping_anyone( av );
}

static void av_prune_dead_sessions();

void host_game_tick()
{
    if( !host_is_running() ) {
        return;
    }
    if( host_session_count() == 0 ) {
        // DDA MP v4.0a-272: even with the last client gone, release any avatar
        // that was driving. Otherwise its cruise target keeps accelerating
        // the car while the host keeps turning.
        av_prune_dead_sessions();
        return;
    }
    // DDA MP v4.0a-223: a client that went silent gets a PING; one unanswered
    // PING means the connection is gone, so the session is dropped and the
    // strict round gate stops waiting for it. The avatar itself is left in the
    // world exactly like a clean disconnect, so a reconnect can resume it.
    for( int dead_sid : netplay::host_heartbeat_tick( mp_session_heartbeat_busy ) ) {
        const std::string dead_name = netplay::host_session_name( dead_sid );
        const std::string dead_label = dead_name.empty() ? std::string( "?" ) : dead_name;
        netplay::host_drop_session( dead_sid );
        if( netplay::mp_diag_enabled() ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "hb drop sid=%d name=%s\n", dead_sid, dead_label.c_str() );
                std::fclose( f );
            }
        }
        const std::string text = string_format(
                                     netplay::fork_text( "%s lost connection." ), dead_label );
        add_msg( "%s", text.c_str() );
        for( int other_sid : netplay::host_session_ids() ) {
            if( other_sid != dead_sid ) {
                netplay::host_send_event_to_sid( other_sid, text, 0 );
            }
        }
    }
    if( !get_map().inbounds( get_avatar().pos_bub() ) ) {
        return; // no world yet
    }
    // DDA MP v4.0a-142: create/follow split regions before the frames are
    // built, so a player that walked away already has its own map.
    host_region_sync();
    // DDA MP test hook: one host-only log line, to verify it never reaches
    // the clients.
    if( const char *test_mark = std::getenv( "DDA_MP_TEST_HOST_MARK" );
        test_mark != nullptr && test_mark[0] != '\0' ) {
        static bool mp_test_mark_done = false;
        if( !mp_test_mark_done ) {
            mp_test_mark_done = true;
            add_msg( "HOSTMARK" );
            if( netplay::mp_diag_enabled() ) {
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "test: host mark\n" );
                    std::fclose( f );
                }
            }
        }
    }
    // DDA MP v4.0a-143 test hook: let an automated run exercise the region
    // tick without driving the host player. It calls exactly the same path the
    // world turn uses.
    if( const char *test_tick = std::getenv( "DDA_MP_TEST_TICK" );
        test_tick != nullptr && test_tick[0] != '\0' ) {
        static auto mp_last_test_tick = std::chrono::steady_clock::now() -
                                        std::chrono::seconds( 5 );
        const auto mp_now = std::chrono::steady_clock::now();
        if( mp_now - mp_last_test_tick > std::chrono::seconds( 1 ) ) {
            mp_last_test_tick = mp_now;
            g->mp_tick_split_regions();
        }
    }
    for( int sid : netplay::host_session_ids() ) {
        // Each frame is built in its own region: get_map(), the viewer and
        // the creature tracker then describe the player's bubble, not the
        // host's. The scope restores the host context on exit.
        region_scope scope( sid );
        npc *viewer = av_session_npc( sid );
        // DDA MP test hook: simulate the avatar NPC being transiently
        // unavailable, which used to send a host-centred watcher frame to a
        // bound client and made its @ jump back towards the host.
        if( const char *test_drop = std::getenv( "DDA_MP_TEST_DROP_AVATAR" );
            test_drop != nullptr && test_drop[0] != '\0' && viewer != nullptr ) {
            static int mp_drop_no = 0;
            ++mp_drop_no;
            if( mp_drop_no % 3 != 0 ) {
                viewer = nullptr;
            }
        }
        if( viewer != nullptr && !get_map().inbounds( viewer->pos_bub() ) ) {
            if( scope.split() ) {
                g->mp_anchor_map_on( *viewer, true );
            } else {
                // Host-region avatar outside the host map: keep the last
                // painted frame instead of painting darkness over it.
                continue;
            }
        }
        tripoint_bub_ms center = av_session_center( sid );
        if( viewer != nullptr && !scope.split() ) {
            // DDA MP v4.0a-6: the streamed frame must fit inside the host map.
            // Re-anchor on the avatar, then hand the bubble back to the host.
            if( center.x() < FRAMEW / 2 || center.y() < FRAMEH / 2 ||
                center.x() + FRAMEW / 2 >= MAPSIZE_X ||
                center.y() + FRAMEH / 2 >= MAPSIZE_Y ) {
                g->mp_anchor_map_on( *viewer, true );
                center = viewer->pos_bub();
                g->mp_anchor_map_on( get_avatar() );
            }
        }
        // A bound session whose avatar NPC could not be resolved for this
        // frame must not receive a watcher frame centred on the host: the
        // client sets its own mirror avatar to the frame origin, so the @
        // jumps back to the host and then forward again. Keep its last frame.
        if( viewer == nullptr && av_sid_to_npc.find( sid ) != av_sid_to_npc.end() ) {
            if( mp_diag_enabled() ) {
                if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "srv snap skip: bound sid=%d has no npc\n", sid );
                    std::fclose( f );
                }
            }
            continue;
        }
        av_send_session_picture( sid, center, viewer );
    }
}
/* DDA MP v3.9: the host streams snapshots only on its own turn, so an idle
 * host would leave a freshly-loaded client staring at its menu until somebody
 * pressed a key. The client polls with SNAP_REQ instead; the reader threads
 * must not touch game state, so this consumes the flag on the host main
 * thread and answers with the current picture. No-op without a request. */
static void av_send_status( int sid );
static void mp_diag_mark( const char *what, int sid );

void host_pump_snapshot_requests(){
    if( !host_pop_snapshot_request() ) {
        return;
    }
    host_game_tick();
    // DDA MP v4.0a-9: a freshly joined client asks for its first picture right
    // away; push the sidebar and sheet along with it instead of waiting for
    // the first world turn.
    for( int sid : netplay::host_session_ids() ) {
        mp_diag_mark( "snapreq-status", sid );
        av_send_status( sid );
    }
}

/* ------------------------------------------------------------------ */
/* remote input                                                        */
/* ------------------------------------------------------------------ */

/* DDA MP v4.0a-2: wire key code -> engine action name (shared by the
 * legacy watcher injection and the per-session avatar routing). */
static std::string mp_key_action( uint32_t code )
{
    switch( code ) {
        case 1:
            return "LEFT";
        case 2:
            return "RIGHT";
        case 3:
            return "UP";
        case 4:
            return "DOWN";
        case 10:
            return "CONFIRM";
        case 11:
            // DDA MP v4.0a-2: one clean engine turn ("pause" == . / 5): the
            // host player stalls while the calendar/weather/NPC AI run the
            // normal turn pipeline
            return "pause";
        case 12:
            return "RIGHTUP";
        case 13:
            return "RIGHTDOWN";
        case 14:
            return "LEFTUP";
        case 15:
            return "LEFTDOWN";
        case 20:
            // DDA MP v4.0a-14: pass the turn without moving.
            return "WAIT";
        default:
            return {};
    }
}

bool host_pop_action( std::string &action )
{
    uint32_t code = 0;
    if( !host_pop_key( code ) ) {
        return false;
    }
    action = mp_key_action( code );
    return !action.empty();
}

/* ------------------------------------------------------------------ */
/* DDA MP v4.0: per-session avatars                                    */
/* ------------------------------------------------------------------ */

namespace {

static const efftype_id effect_sleep( "sleep" );

/* one netplay-controlled avatar in the host's world: we only need its
 * display name (the key clients use to resume) and the character_id of
 * the world npc that carries the avatar */
struct av_rec {
    std::string name;
    int npc_id = 0;
};

bool av_registry_path( cata_path &out )
{
    if( world_generator == nullptr || world_generator->active_world == nullptr ) {
        return false;
    }
    out = world_generator->active_world->folder_path() / "netplay_avatars.json";
    return true;
}

/* DDA MP v4.0a-270: a client profile (and an avatar saved by an older build)
 * carries no NPC class/template. npc::deserialize then leaves `myclass` at
 * NC_NONE and falls back to `idz = myclass.str()`, which raises "Tried to get
 * invalid npc: NC_NONE" on the first portrait/snippet lookup. Repair both on
 * every load, create and resume. */
static void av_fix_identity( npc &n )
{
    if( n.myclass.is_null() || n.myclass == npc_class_id( "NC_NONE" ) ) {
        n.myclass = npc_class_id( "NC_SHOPKEEP" );
    }
    if( !n.idz.is_valid() ) {
        // A null template is valid for an avatar: portrait/snippet lookups
        // skip it instead of dereferencing an invalid id.
        n.idz = string_id<npc_template>::NULL_ID();
    }
    // DDA MP v4.0a-357: a remote player belongs to the same player faction as
    // the host avatar. Without this, vehicles/camps/corpses/followers treat
    // the client as an outsider (theft prompts, no camp access, hostile
    // follower checks). set_fac() also retags carried items to your_followers.
    if( n.get_fac_id() != your_fac ) {
        n.set_fac( your_fac );
    }
    // DDA MP v4.0a-343: the session avatar belongs to a player, so books must
    // be identified by reading them instead of inheriting the NPC shortcut.
    n.set_player_identification( true );
    // DDA MP v4.0a-345: avatars saved before identification state existed were
    // always-identified. Keep their old book knowledge once, then track new
    // identification normally. Fresh profiles have no unique_id yet here.
    if( n.identification_version() == 0 ) {
        if( n.get_unique_id().rfind( "netplay_avatar:", 0 ) == 0 ) {
            for( const auto &recipe_pair : recipe_dict ) {
                for( const auto &book_pair : recipe_pair.second.booksets ) {
                    n.identify_silent( book_pair.first );
                }
            }
        }
        n.set_identification_version( 1 );
    }
}

shared_ptr_fast<npc> av_find_npc( int npc_id )
{
    if( npc_id <= 0 ) {
        return nullptr;
    }
    shared_ptr_fast<npc> found = overmap_buffer.find_npc( character_id( npc_id ) );
    if( found && found->get_unique_id().rfind( "netplay_avatar:", 0 ) == 0 ) {
        // DDA MP v4.0a-275: repair avatars restored from saves written before
        // the NC_NONE fix, before any list/status/dialogue path touches them.
        av_fix_identity( *found );
    }
    return found;
}

bool av_npc_alive( const shared_ptr_fast<npc> &p )
{
    return p && !p->is_dead();
}

/* The registry stores npc ids, but a restarted host resets its id counter
 * and ids in the file can go stale. Every avatar npc carries the world
 * marker "netplay_avatar:<nick>", which is the real source of truth. */
shared_ptr_fast<npc> av_find_marked_npc( const std::string &nick )
{
    const std::string marker = "netplay_avatar:" + nick;
    for( auto &elem : overmap_buffer.get_npcs_near_player( 600 ) ) {
        if( elem && av_npc_alive( elem ) && elem->get_unique_id() == marker ) {
            av_fix_identity( *elem );
            return elem;
        }
    }
    return nullptr;
}

std::vector<av_rec> av_registry_load();
void av_registry_save( const std::vector<av_rec> &recs );

std::vector<av_rec> av_registry_load()
{
    std::vector<av_rec> out;
    cata_path path;
    if( !av_registry_path( path ) ) {
        return out;
    }
    std::string text;
    // optional: a fresh world has no registry yet and that is not an error вЂ”
    // a blocking debug error panel here freezes the host main loop and makes
    // the connecting client miss its avatar answer.
    read_from_file_optional( path, [&]( std::istream &is ) {
        try {
            std::ostringstream ss;
            ss << is.rdbuf();
            JsonValue jsin = json_loader::from_string( ss.str() );
            JsonArray arr = jsin.get_array();
            while( arr.has_more() ) {
                JsonObject jo = arr.next_object();
                av_rec rec;
                jo.read( "name", rec.name );
                jo.read( "npc_id", rec.npc_id );
                if( rec.name.empty() || rec.npc_id <= 0 ) {
                    continue;
                }
                // older hosts restarted with a reset id counter and could
                // save several entries pointing at the same npc id; the
                // first wins, the rest are duplicates
                bool dup = false;
                for( const av_rec &prev : out ) {
                    if( prev.npc_id == rec.npc_id ) {
                        dup = true;
                        break;
                    }
                }
                if( dup ) {
                    continue;
                }
                out.push_back( rec );
            }
        } catch( const JsonError & ) {
            // corrupt registry: treat as empty, it will be rewritten on save
        }
    } );
    // v4.0a-1: prune entries whose world npc no longer exists or is dead (a
    // restarted host with a reset id counter would keep stale ids forever).
    std::vector<av_rec> live;
    for( const av_rec &rec : out ) {
        if( av_npc_alive( av_find_npc( rec.npc_id ) ) ) {
            live.push_back( rec );
        }
    }
    if( live.size() != out.size() ) {
        av_registry_save( live );
    }
    return live;
}

void av_registry_save( const std::vector<av_rec> &recs )
{
    cata_path path;
    if( !av_registry_path( path ) ) {
        return;
    }
    write_to_file( path, [&]( std::ostream &os ) {
        JsonOut json( os );
        json.start_array();
        for( const av_rec &rec : recs ) {
            json.start_object();
            json.member( "name", rec.name );
            json.member( "npc_id", rec.npc_id );
            json.end_object();
        }
        json.end_array();
    } );
}

void av_reply_deny( int sid, const std::string &why )
{
    host_send_avatar_reply( sid, frame::AVATAR_DENIED, encode_avatar_text( why ) );
}

} // namespace

/* DDA MP v4.0a-2: bind bookkeeping. av_sid_to_npc itself lives next to
 * av_session_center (snapshot section). Written on bind (resume/create),
 * consumed by the key pump on the same main thread вЂ” no locking needed.
 * Rebinding kicks the previous session off the avatar (last client with
 * the nick wins). */
static void av_bind_session( int sid, int npc_id )
{
    for( auto it = av_sid_to_npc.begin(); it != av_sid_to_npc.end(); ) {
        if( it->second == npc_id && it->first != sid ) {
            it = av_sid_to_npc.erase( it );
        } else {
            ++it;
        }
    }
    av_sid_to_npc[sid] = npc_id;
    av_death_notified.erase( sid );
    mp_round_start = std::chrono::steady_clock::now();
}

/* DDA MP v4.0a-255: a client profile (or a registry entry saved by an older
 * build) can carry in_vehicle=true even though the host map has no vehicle
 * under the avatar: the client's local car is not the host's. The session then
 * refuses every step with "You are in a vehicle..." while ^ reports "You can't
 * drive here." Clear the flag whenever no vehicle exists at the avatar tile. */
static void av_fix_vehicle_state( npc &n )
{
    map &here = get_map();
    const optional_vpart_position vp = here.veh_at( n.pos_bub() );
    if( !vp ) {
        if( n.in_vehicle || n.controlling_vehicle ) {
            n.in_vehicle = false;
            n.controlling_vehicle = false;
        }
        return;
    }
    // DDA MP v4.0a-276: a restored profile can claim control while the avatar
    // sits on a passenger/cargo part. The stock pldrive refuses that; our
    // direct call would not, so drop control unless this part has CONTROLS.
    if( n.controlling_vehicle &&
        vp->vehicle().avail_part_with_feature( vp->mount_pos(), "CONTROLS" ) < 0 ) {
        n.controlling_vehicle = false;
    }
}

/* DDA MP v4.0a-270: identity repair lives next to av_find_npc; every loaded
 * avatar passes through it before list/status/dialogue. */

/* DDA MP v4.0a-361: a newly bound client avatar can be missing from the
 * host's screen until the host takes a world turn. Rebuild the host map/light
 * cache and force one redraw so the remote body appears immediately. */
static void mp_refresh_host_view_after_bind()
{
    map &host_here = g->mp_host_map();
    g->load_npcs( &host_here );
    avatar &host = get_avatar();
    const tripoint_bub_ms hp = host_here.get_bub( host.pos_abs() );
    if( host_here.inbounds( hp ) ) {
        host_here.build_map_cache( hp.z() );
        host_here.update_visibility_cache( hp.z() );
    }
    g->invalidate_main_ui_adaptor();
    if( netplay::mp_diag_enabled() ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            for( int sid : netplay::host_session_ids() ) {
                npc *av = host_session_avatar_npc( sid );
                if( av == nullptr ) {
                    continue;
                }
                const int dist = rl_dist( host.pos_abs(), av->pos_abs() );
                std::fprintf( f,
                              "host view refresh sid=%d active=%d seen=%d dist=%d pos=%d,%d\n",
                              sid, av->is_active() ? 1 : 0,
                              host.sees( host_here, *av ) ? 1 : 0, dist,
                              av->pos_abs().x(), av->pos_abs().y() );
            }
            std::fclose( f );
        }
    }
}

/* DDA MP v4.0a-362: deterministic terrain/mount fixtures for the player-path
 * tests. The session avatar is the only player body in these runs, so the
 * fixture can freely reshape the few tiles it needs. */
static void mp_test_player_path_fixture( npc &av )
{
    const char *mode_env = std::getenv( "DDA_MP_TEST_PLAYER_PATH" );
    if( mode_env == nullptr || mode_env[0] == '\0' ) {
        return;
    }
    static bool fixture_done = false;
    if( fixture_done ) {
        return;
    }
    fixture_done = true;
    const std::string mode( mode_env );
    const bool do_mount = mode == "mount_swim" || mode == "mount_stairs";
    const bool do_swim = mode == "swim" || mode == "mount_swim";
    const bool do_stairs = mode == "stairs" || mode == "mount_stairs";
    const bool do_ramp = mode == "ramp";
    const bool do_phase = mode == "phase";
    map &here = get_map();
    const auto clear_tile = [&]( const tripoint_bub_ms & p ) {
        if( here.inbounds( p ) ) {
            here.furn_set( p, furn_str_id::NULL_ID() );
            here.i_clear( p );
        }
    };
    int mounted = 0;
    if( do_mount ) {
        static const point mount_offs[] = { { 0, -1 }, { -1, 0 }, { 0, 1 }, { 1, 0 } };
        for( const point &off : mount_offs ) {
            const tripoint_bub_ms hp = av.pos_bub() + tripoint_rel_ms( off.x, off.y, 0 );
            if( !here.inbounds( hp ) || here.veh_at( hp ) || !g->is_empty( hp ) ||
                !here.passable( hp ) ) {
                continue;
            }
            monster *horse = g->place_critter_at( mtype_id( "mon_horse" ), hp );
            if( horse != nullptr ) {
                horse->friendly = 1;
                av.mount_creature( *horse );
                mounted = av.is_mounted() ? 1 : 0;
                break;
            }
        }
    }
    const tripoint_bub_ms cur = av.pos_bub();
    int above_ok = 0;
    if( do_swim ) {
        const tripoint_bub_ms east = cur + tripoint_rel_ms( 1, 0, 0 );
        if( here.inbounds( east ) ) {
            clear_tile( east );
            here.ter_set( east, ter_id( "t_water_dp" ), false );
        }
    }
    if( do_stairs || do_ramp ) {
        clear_tile( cur );
        here.ter_set( cur, ter_id( do_ramp ? "t_ramp_up_high" : "t_stairs_up" ),
                      false );
        const tripoint_bub_ms above = cur + tripoint_rel_ms( 0, 0, 1 );
        if( here.inbounds( above ) ) {
            clear_tile( above );
            here.ter_set( above, ter_id( "t_floor" ), false );
            above_ok = here.passable( above ) ? 1 : 0;
        }
    }
    if( do_phase ) {
        const tripoint_bub_ms east = cur + tripoint_rel_ms( 1, 0, 0 );
        if( here.inbounds( east ) ) {
            clear_tile( east );
            here.ter_set( east, ter_id( "t_wall" ), false );
        }
        av.set_max_power_level( units::from_kilojoule( 2000 ) );
        av.set_power_level( units::from_kilojoule( 1000 ) );
        const bionic_id probability_travel( "bio_probability_travel" );
        av.add_bionic( probability_travel, 0, true );
        if( const std::optional<bionic *> bio = av.find_bionic_by_type( probability_travel ) ) {
            av.activate_bionic( **bio, false );
        }
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "test player path fixture mode=%s mount=%d at=%d,%d,%d "
                      "above_ok=%d swim_east=%d phase=%d power=%d active=%d\n",
                      mode.c_str(), mounted, cur.x(), cur.y(), cur.z(), above_ok,
                      do_swim ? 1 : 0, do_phase ? 1 : 0, av.get_power_level().value(),
                      do_phase && av.has_active_bionic(
                          bionic_id( "bio_probability_travel" ) ) ? 1 : 0 );
        std::fclose( f );
    }
}

/* DDA MP v4.0a-362: a remote action mutated the world the host is showing.
 * The host pump used to refresh only the client's own frame, leaving the
 * host's terrain/vehicle window on the previous frame until the host moved.
 * Mark the host view dirty whenever a remote key/action/intent was handled. */
static void mp_mark_host_view_dirty()
{
    if( !host_is_running() || g == nullptr ) {
        return;
    }
    g->mp_host_map().invalidate_visibility_cache();
    g->invalidate_main_ui_adaptor();
}

static void av_wake( const shared_ptr_fast<npc> &npc_ptr )
{
    // DDA MP v4.0a-362: resuming a frozen session avatar must not replay the
    // disconnected interval as hunger/thirst/sleep loss. A profile created
    // with oxygen=0 must also not start drowning on its first breath.
    npc_ptr->set_last_updated( calendar::turn );
    if( npc_ptr->oxygen <= 0 ) {
        npc_ptr->oxygen = npc_ptr->get_oxygen_max();
    }
    npc_ptr->remove_effect( effect_sleep );
    npc_ptr->wake_up();
    av_fix_vehicle_state( *npc_ptr );
    av_fix_identity( *npc_ptr );
    mp_test_player_path_fixture( *npc_ptr );
    // DDA MP test hook: spawn a charged golf cart under the first session
    // avatar and board it, so an automated run can verify engine start and
    // pldrive on the client without touching the user's world.
    static bool mp_test_golf_done = false;
    if( !mp_test_golf_done ) {
        const char *test_golf = std::getenv( "DDA_MP_TEST_GOLF" );
        if( test_golf != nullptr && test_golf[0] != '\0' ) {
            mp_test_golf_done = true;
            mp_ctrl_log( "test golf env seen" );
            map &here = get_map();
            const tripoint_bub_ms p = npc_ptr->pos_bub();
            std::optional<tripoint_bub_ms> spot;
            for( int pass = 0; pass < 2 && !spot; ++pass ) {
                for( int r = 0; r <= 16 && !spot; ++r ) {
                    for( const tripoint_bub_ms &cand : here.points_in_radius( p, r ) ) {
                        if( !here.inbounds( cand ) ) {
                            continue;
                        }
                        if( pass == 0 && !here.is_outside( cand ) ) {
                            continue;
                        }
                        bool clear = true;
                        for( int dy = -2; dy <= 2 && clear; ++dy ) {
                            for( int dx = -2; dx <= 2 && clear; ++dx ) {
                                const tripoint_bub_ms q = cand + tripoint_rel_ms( dx, dy, 0 );
                                if( !here.inbounds( q ) || !here.passable( q ) ||
                                    ( q != p && here.veh_at( q ) ) ) {
                                    clear = false;
                                }
                            }
                        }
                        // The client test drives north, so require a clear
                        // three-wide lane ahead of the spawn.
                        for( int ny = -1; ny >= -14 && clear; --ny ) {
                            for( int nx = -1; nx <= 1 && clear; ++nx ) {
                                const tripoint_bub_ms q = cand + tripoint_rel_ms( nx, ny, 0 );
                                if( !here.inbounds( q ) || !here.passable( q ) ||
                                    ( q != p && here.veh_at( q ) ) ) {
                                    clear = false;
                                }
                            }
                        }
                        if( clear ) {
                            spot = cand;
                            break;
                        }
                    }
                }
            }
            if( spot ) {
                const char *test_model = std::getenv( "DDA_MP_TEST_GOLF_MODEL" );
                const std::string model = test_model != nullptr && test_model[0] != '\0' ?
                                          test_model : "golf_cart";
                npc_ptr->setpos( here, *spot, false );
                vehicle *veh = here.add_vehicle( vproto_id( model ), *spot, -90_degrees,
                                                 100, veh_spawn_status::UNDAMAGED, true, true );
                if( veh != nullptr ) {
                    // Test menu coverage: let the test car show its ordinary
                    // entries even if the prototype spawned locked. Clear the
                    // lock before boarding so boarding cannot raise a theft
                    // prompt on the host.
                    veh->is_locked = false;
                    veh->is_alarm_on = false;
                    here.board_vehicle( *spot, npc_ptr.get() );
                    if( const char *test_oxy = std::getenv( "DDA_MP_TEST_OXYGEN" );
                        test_oxy != nullptr && test_oxy[0] != '\0' ) {
                        npc_ptr->oxygen = std::atoi( test_oxy );
                        mp_ctrl_log( string_format( "test oxygen=%d max=%d", npc_ptr->oxygen,
                                                    npc_ptr->get_oxygen_max() ) );
                    }
                    mp_ctrl_log( string_format( "test golf spawned at %d,%d model=%s",
                                                spot->x(), spot->y(), model.c_str() ) );
                } else {
                    mp_ctrl_log( string_format( "test golf add failed at %d,%d model=%s",
                                                spot->x(), spot->y(), model.c_str() ) );
                }
            } else {
                mp_ctrl_log( "test golf no free tile" );
            }
        }
    }
    // DDA MP v4.0a-309 test hooks: two same-type items with different damage
    // (pickup uid path) and a loaded pistol (fire validation), spawned once.
    static bool mp_test_audit_done = false;
    if( !mp_test_audit_done ) {
        const bool mp_pick = std::getenv( "DDA_MP_TEST_PICKUP_UID" ) != nullptr;
        const bool mp_fire = std::getenv( "DDA_MP_TEST_FIRE" ) != nullptr;
        if( mp_pick || mp_fire ) {
            mp_test_audit_done = true;
            map &here = get_map();
            const tripoint_bub_ms p = npc_ptr->pos_bub();
            if( mp_pick ) {
                // A non-charge item: charge-count items (rocks, rags) ignore
                // damage and merge into one stack, so they cannot prove
                // damage-based uid addressing.
                item twin_a( itype_id( "screwdriver" ) );
                item twin_b( itype_id( "screwdriver" ) );
                // Different vars keep the twins from stacking, so the listing
                // really has two same-type rows with different uids/damage.
                twin_a.set_var( "test_twin", "a" );
                twin_b.set_var( "test_twin", "b" );
                twin_b.set_damage( 1 );
                here.add_item_or_charges( p, twin_a, false );
                here.add_item_or_charges( p, twin_b, false );
            }
            if( mp_fire ) {
                item gun( itype_id( "glock_19" ) );
                gun.ammo_set( itype_id( "9mm" ), 10 );
                npc_ptr->set_wielded_item( gun );
            }
            if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                std::fprintf( f, "test audit items pick=%d fire=%d\n",
                              mp_pick ? 1 : 0, mp_fire ? 1 : 0 );
                std::fclose( f );
            }
        }
    }
}

/* DDA MP v4.0a-214: a malformed client profile must never pop a modal on the
 * host вЂ” a debugmsg() dialog blocks the whole session (the host stops pumping
 * keys, so every other client freezes too). Remote avatar data is validated
 * and repaired where possible; anything left is logged, not prompted. */
struct mp_quiet_remote_data {
    bool prev_debug = false;
    bool prev_popup = false;
    mp_quiet_remote_data() :
        prev_debug( debug_prompts_suppressed() ),
        prev_popup( popups_suppressed() ) {
        debug_suppress_prompts( true );
        popup_suppress( true );
    }
    ~mp_quiet_remote_data() {
        debug_suppress_prompts( prev_debug );
        popup_suppress( prev_popup );
    }
};

/* DDA MP v4.0a-217: run a mission phase as the session avatar, not the host
 * player. */
struct mp_mission_player_scope {
    explicit mp_mission_player_scope( Character &who ) {
        set_mission_effects_player( &who );
    }
    ~mp_mission_player_scope() {
        set_mission_effects_player( nullptr );
    }
};

static void host_handle_one_avatar_op( const avatar_op &op )
{
    // A profile from a client is untrusted: never let its validation open a
    // modal on the host.
    mp_quiet_remote_data quiet;
    // The host must actually be running a game to add an avatar to the world.
    map &here = get_map();
    avatar &host = get_avatar();
    if( !here.inbounds( host.pos_bub() ) ) {
        av_reply_deny( op.sid, netplay::fork_text( "Host is not running a game yet." ) );
        return;
    }

    std::vector<av_rec> recs = av_registry_load();

    if( op.kind == 1 ) {
        // Announce the join in the host's message log: "{Name} connected".
        // The list request arrives exactly once per connect, right after
        // the client finished loading the host's world data.
        add_msg( netplay::fork_text( "%s connected." ), op.nick );

        // list request: report the avatar owned by the requesting nick. This
        // is also the self-heal point: if the registry's npc id went stale
        // or points at a regular NPC with a recycled id, re-point it at the
        // npc carrying the netplay_avatar:<nick> marker.
        std::vector<avatar_entry> list;
        bool healed = false;
        const std::string marker = "netplay_avatar:" + op.nick;
        for( av_rec &rec : recs ) {
            if( rec.name != op.nick ) {
                continue;
            }
            shared_ptr_fast<npc> npc_ptr = av_find_npc( rec.npc_id );
            if( !av_npc_alive( npc_ptr ) ||
                npc_ptr->get_unique_id() != marker ) {
                npc_ptr = av_find_marked_npc( op.nick );
                if( npc_ptr ) {
                    rec.npc_id = npc_ptr->getID().get_value();
                    healed = true;
                }
            }
            avatar_entry e;
            e.name = rec.name;
            e.alive = av_npc_alive( npc_ptr );
            // DDA MP v4.0a-214: report whether another session already drives
            // this avatar (the host supports several sessions now).
            e.in_session = false;
            for( const auto &bound : av_sid_to_npc ) {
                if( bound.second == rec.npc_id ) {
                    e.in_session = true;
                    break;
                }
            }
            list.push_back( e );
        }
        if( healed ) {
            av_registry_save( recs );
        }
        host_send_avatar_reply( op.sid, frame::AVATAR_LIST, encode_avatar_list( list ) );
        return;
    }

    if( op.kind == 2 ) {
        // resume: bind this session to an existing living avatar owned by
        // this nick. Validate the world marker, not just the numeric id: a
        // rolled-back save can recycle that id onto an ordinary NPC.
        av_rec *found = nullptr;
        for( av_rec &rec : recs ) {
            if( rec.name == op.nick ) {
                found = &rec;
                break;
            }
        }
        shared_ptr_fast<npc> npc_ptr = found ? av_find_npc( found->npc_id ) : nullptr;
        const std::string marker = "netplay_avatar:" + op.nick;
        if( !av_npc_alive( npc_ptr ) ||
            npc_ptr->get_unique_id() != marker ) {
            npc_ptr = av_find_marked_npc( op.nick );
            if( npc_ptr != nullptr && found != nullptr ) {
                found->npc_id = npc_ptr->getID().get_value();
                av_registry_save( recs );
            }
        }
        if( found == nullptr || !av_npc_alive( npc_ptr ) ) {
            av_reply_deny( op.sid,
                           string_format( _( "No living avatar for nick \"%s\"." ),
                                          op.nick ) );
            return;
        }
        // v4.0a-2: the client takes the wheel вЂ” wake the avatar up and
        // route this session's keystrokes to it.
        av_wake( npc_ptr );
        av_bind_session( op.sid, npc_ptr->getID().get_value() );
        av_speed_cache[op.sid] = npc_ptr->get_speed();
        // A reconnect has a new sid but the same avatar; rebuild the mission
        // list from the assigned character so the journal survives the crash.
        rebuild_session_missions( *npc_ptr );
        if( netplay::mp_diag_enabled() ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "avatar resume nick=%s id=%d sid=%d pos=%d,%d\n",
                              op.nick.c_str(), npc_ptr->getID().get_value(), op.sid,
                              npc_ptr->pos_bub().x(), npc_ptr->pos_bub().y() );
                std::fclose( f );
            }
        }
        host_send_avatar_reply( op.sid, frame::AVATAR_OK, encode_avatar_text( found->name ) );
        // DDA MP v4.0a-214: push the first status (panel layout + character
        // mirror) right away; without it a newly bound session has no mirror
        // until the next host action touches its avatar.
        av_send_status( op.sid );
        mp_refresh_host_view_after_bind();
        return;
    }

    if( op.kind == 3 ) {
        // create: one avatar per nick; a client that owns a live avatar must
        // resume it instead of recreating.
        if( op.nick.empty() || op.nick.size() > 40 ) {
            av_reply_deny( op.sid, netplay::fork_text( "Invalid nickname." ) );
            return;
        }
        for( const av_rec &rec : recs ) {
            if( rec.name == op.nick && av_npc_alive( av_find_npc( rec.npc_id ) ) ) {
                av_reply_deny( op.sid,
                               _( "This nickname already owns a live avatar. "
                                  "Reconnect to resume it instead of creating a new one." ) );
                return;
            }
        }
        // rebuild the npc from the profile json (avatar::serialize output)
        shared_ptr_fast<npc> npc_ptr;
        try {
            JsonValue jv = json_loader::from_string( op.json );
            JsonObject jo = jv.get_object();
            // The profile was serialized from the client's avatar and carries
            // avatar-specific members npc::load never reads (profession and
            // friends); allow them to remain unconsumed.
            jo.allow_omitted_members();
            npc_ptr = make_shared_fast<npc>();
            npc_ptr->deserialize( jo );
            // DDA MP v4.0a-362: old clients (and the native creator before
            // this fix) serialize last_updated=0. Trust the host clock, not
            // the profile, or the first update_body() applies years of needs.
            npc_ptr->set_last_updated( calendar::turn );
            // A headless profile starts with oxygen=0 and the frozen on_load
            // path no longer refills it; start the session with full breath.
            npc_ptr->oxygen = npc_ptr->get_oxygen_max();
            npc_ptr->set_underwater( false );
            // DDA MP: player profiles carry no NPC class; repair the identity
            // before the avatar enters the world (also done on every resume).
            av_fix_identity( *npc_ptr );
            if( !npc_ptr->get_fac_id().str().empty() ) {
                npc_ptr->set_fac( npc_ptr->get_fac_id() );
            }
            // DDA MP v4.0a-215: a profile without a base speed can never
            // spend a move point; treat it as a normal human instead of
            // freezing that session forever.
            if( npc_ptr->get_speed() <= 0 ) {
                npc_ptr->set_speed_base( 100 );
            }
            if( netplay::mp_diag_enabled() ) {
                const std::vector<bodypart_id> parts =
                    npc_ptr->get_all_body_parts( get_body_part_flags::only_main );
                int vitals = 0;
                for( const bodypart_id &bp : parts ) {
                    if( bp->is_vital ) {
                        ++vitals;
                    }
                }
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f,
                                  "avatar create parts=%d vitals=%d speed=%d hp=%d/%d "
                                  "thirst=%d hunger=%d sleep=%d nick=%s\n",
                                  static_cast<int>( parts.size() ), vitals,
                                  npc_ptr->get_speed(), npc_ptr->get_hp(),
                                  npc_ptr->get_hp_max(), npc_ptr->get_thirst(),
                                  npc_ptr->get_hunger(), npc_ptr->get_sleepiness(),
                                  op.nick.c_str() );
                    std::fclose( f );
                }
            }
        } catch( const JsonError &e ) {
            npc_ptr = nullptr;
            av_reply_deny( op.sid, string_format( netplay::fork_text( "Bad avatar profile: %s" ), e.what() ) );
            return;
        }
        // find a free passable tile on a ring around the host avatar
        bool ok = false;
        tripoint_bub_ms spot;
        const tripoint_bub_ms hp = host.pos_bub();
        for( int r = 1; r <= 6 && !ok; ++r ) {
            for( int dy = -r; dy <= r && !ok; ++dy ) {
                for( int dx = -r; dx <= r && !ok; ++dx ) {
                    if( std::abs( dx ) != r && std::abs( dy ) != r ) {
                        continue; // walk the ring only
                    }
                    const tripoint_bub_ms cand( hp.x() + dx, hp.y() + dy, hp.z() );
                    if( !here.inbounds( cand ) || !here.passable( cand ) ||
                        here.veh_at( cand ) ||
                        get_creature_tracker().creature_at( cand, true ) ) {
                        continue;
                    }
                    spot = cand;
                    ok = true;
                }
            }
        }
        if( !ok ) {
            av_reply_deny( op.sid, netplay::fork_text( "No free tile near the host avatar to spawn in." ) );
            return;
        }
        character_id new_id = g->assign_npc_id();
        // Protect against a reset id counter across host restarts: an npc
        // with this id may already be loaded in the overmap, keep drawing
        // until a free id shows up.
        while( av_find_npc( new_id.get_value() ) != nullptr ) {
            new_id = g->assign_npc_id();
        }
        npc_ptr->setID( new_id, true );
        npc_ptr->set_unique_id( "netplay_avatar:" + op.nick );
        // v4.0a-1: the avatar rests while its player is away; the a2 step
        // wakes it right away вЂ” the client starts driving it immediately.
        npc_ptr->add_effect( effect_sleep, time_duration::from_days( 3000 ) );
        npc_ptr->spawn_at_precise( here.get_abs( spot ) );
        overmap_buffer.insert_npc( npc_ptr );
        g->load_npcs();
        // DDA MP v4.0a-216: one registry row per nick. A dead avatar leaves
        // its old row behind; a respawn replaces it instead of stacking.
        recs.erase( std::remove_if( recs.begin(), recs.end(),
        [&]( const av_rec & r ) {
            return r.name == op.nick;
        } ), recs.end() );
        recs.push_back( av_rec{ op.nick, new_id.get_value() } );
        av_registry_save( recs );
        av_wake( npc_ptr );
        {
            const auto old_bind = av_sid_to_npc.find( op.sid );
            if( old_bind != av_sid_to_npc.end() ) {
                clear_session_missions_for( old_bind->second );
            }
        }
        av_bind_session( op.sid, new_id.get_value() );
        av_speed_cache[op.sid] = npc_ptr->get_speed();
        rebuild_session_missions( *npc_ptr );
        host_send_avatar_reply( op.sid, frame::AVATAR_OK, encode_avatar_text( op.nick ) );
        // DDA MP v4.0a-214: same first-status push as the resume path.
        av_send_status( op.sid );
        mp_refresh_host_view_after_bind();
        return;
    }
}

/* DDA MP v4.0a-216: a dead session avatar must be announced right away.
 * Waiting for the next world turn does not work: once the only client is
 * dead, host_any_active_client() is false and the idle host stops turning. */
static void host_pump_avatar_deaths()
{
    if( !host_is_running() ) {
        return;
    }
    for( int sid : netplay::host_session_ids() ) {
        const auto it = av_sid_to_npc.find( sid );
        if( it == av_sid_to_npc.end() || av_death_notified[sid] ) {
            continue;
        }
        bool dead = false;
        bool via_buf = false;
        bool via_tracker = false;
        shared_ptr_fast<npc> npc_ptr = av_find_npc( it->second );
        if( npc_ptr ) {
            via_buf = true;
            dead = npc_ptr->is_dead();
        } else if( npc *raw = g->critter_by_id<npc>( character_id( it->second ) ) ) {
            via_tracker = true;
            dead = raw->is_dead();
        }
        if( netplay::mp_diag_enabled() ) {
            static auto mp_death_dbg = std::chrono::steady_clock::now();
            const auto mp_death_now = std::chrono::steady_clock::now();
            if( dead || mp_death_now - mp_death_dbg > std::chrono::seconds( 5 ) ) {
                mp_death_dbg = mp_death_now;
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f,
                                  "death check sid=%d npc=%d buf=%d trk=%d dead=%d hp=%d\n",
                                  sid, it->second, via_buf ? 1 : 0,
                                  via_tracker ? 1 : 0, dead ? 1 : 0,
                                  npc_ptr ? npc_ptr->get_hp() : -1 );
                    std::fclose( f );
                }
            }
        }
        if( dead ) {
            av_death_notified[sid] = true;
            clear_session_missions_for( it->second );
            netplay::host_send_event_to_sid(
                sid, netplay::fork_text( "You have died." ),
                netplay::EVENT_DEATH );
            if( netplay::mp_diag_enabled() ) {
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "death notify sid=%d\n", sid );
                    std::fclose( f );
                }
            }
        }
    }
}

/* DDA MP v4.0a-226: sessions that already started the avatar list/create/
 * resume flow. A KEYS frame from such a session is dropped while its bind is
 * pending; a KEYS frame from a session that never started the flow is treated
 * as an attempt to drive the host and gets the session kicked. */
static std::set<int> av_session_avatar_flow;

void host_pump_avatar_ops()
{
    host_pump_avatar_deaths();
    host_region_sync();
    avatar_op op;
    int budget = 16;
    while( budget-- > 0 && host_pop_avatar_op( op ) ) {
        // The client is in the avatar selection/creation flow; do not treat
        // its early input as host control.
        av_session_avatar_flow.insert( op.sid );
        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
            std::fprintf( f, "avatar op sid=%d kind=%d nick=%s\n", op.sid, op.kind, op.nick.c_str() );
            std::fclose( f );
        }
        // DDA MP v4.0a-142: resume/rebind of an avatar that already lives in a
        // split region must see that region's map.
        region_scope scope( op.sid );
        host_handle_one_avatar_op( op );
    }
}

/* DDA MP v4.0a-2: per-session keyboard. Bound sessions steer their own
 * avatar вЂ” one step per movement key, standard collision rules (no forced
 * moves, no pathfinding); any non-movement key is swallowed for now.
 * Sessions without a bound avatar must never drive the host. A KEYS frame
 * from a session that has not started the avatar list/create/resume flow is
 * treated as an attempt to control the host and gets the session kicked; a
 * KEYS frame from a session whose bind is still pending is dropped. */
/* DDA MP v4.0a-2: turn parity. The engine's world turn runs once every
 * bound avatar has stepped since the previous tick, so one player's movement
 * does not fast-forward the world under the others; the host player keeps
 * its own do_turn ticks whenever it acts. Flag map is main-thread only. */
static std::map<int, bool> av_acted_since_tick;
/* DDA MP v4.0a-144: a client finished its order while the host was idle.
 * The next safe point (the host's input wait or the top of the turn) turns
 * that into an automatic host wait, so time keeps flowing without a host
 * keypress. */
static bool mp_client_finished_order = false;
static void av_mark_acted( int sid )
{
    av_acted_since_tick[sid] = true;
    mp_client_finished_order = true;
}
/* DDA MP v4.0a-7: per-session move pool, owned by netplay. The avatar NPC is
 * unloaded and reloaded whenever the reality bubble flips between the host and
 * the client, and the NPC loader resets `moves` to 100 on every load вЂ” the
 * engine pool alone therefore let a client walk without limit. */
static std::map<int, int> av_move_pool;
static std::map<int, std::size_t> av_start_engine_msg;
/* DDA MP v4.0a-7: session is holding an action that cannot pay until the next
 * world turn вЂ” do not retry (and re-hint) it every pump cycle. */
static std::map<int, bool> av_waiting_for_turn;
// Defined with the action-message helpers below; the key pump relays engine
// lines from client movement before that section.
static void mp_forward_new_messages( int sid, std::size_t before_generation );

/* DDA MP v4.0a-272: drop bindings whose session is gone. Called from the
 * round gate and from host_game_tick even when the last session vanished, so
 * an unattended driving avatar is released and its car stops accelerating. */
static void av_prune_dead_sessions()
{
    // NOTE (v4.0a-226): trade/mission/vehicle per-sid maps are not cleared
    // here; they are bounded by the session count and only grow until the
    // host restarts. Accepted for host + 1 client.
    const std::vector<int> sessions = netplay::host_session_ids();
    for( auto it = av_sid_to_npc.begin(); it != av_sid_to_npc.end(); ) {
        if( std::find( sessions.begin(), sessions.end(), it->first ) == sessions.end() ) {
            if( npc *lost = av_session_npc( it->first ) ) {
                if( lost->controlling_vehicle ) {
                    region_scope scope( it->first );
                    map &lost_here = get_map();
                    const tripoint_bub_ms lost_pos = lost->pos_bub();
                    if( lost_here.inbounds( lost_pos ) ) {
                        if( const optional_vpart_position vp = lost_here.veh_at( lost_pos ) ) {
                            vehicle &lost_veh = vp->vehicle();
                            lost_veh.cruise_velocity = 0;
                            lost_veh.is_following = false;
                            lost_veh.is_patrolling = false;
                            lost_veh.autopilot_on = false;
                            lost_veh.is_autodriving = false;
                            clear_vehicle_follow_target( lost_veh );
                        }
                    }
                    lost->controlling_vehicle = false;
                    mp_ctrl_log( string_format( "disconnect release sid=%d av=%d,%d",
                                                it->first, lost_pos.x(), lost_pos.y() ) );
                }
            }
            // DDA MP v4.0a-362: also release follow/autopilot cars that are
            // not under the disconnected avatar's feet, or they would fall
            // back to following the host player.
            clear_vehicle_follow_targets_for( character_id( it->second ) );
            av_acted_since_tick.erase( it->first );
            av_waiting_for_turn.erase( it->first );
            av_move_pool.erase( it->first );
            av_speed_cache.erase( it->first );
            av_construct_pending.erase( it->first );
            av_session_avatar_flow.erase( it->first );
            av_drive_view_state.erase( it->first );
            it = av_sid_to_npc.erase( it );
        } else {
            ++it;
        }
    }
}

static bool av_all_acted()
{
    av_prune_dead_sessions();
    for( const auto &entry : av_sid_to_npc ) {
        // DDA MP v4.0a-88: an AFK (long wait) session must not block the
        // others; it does not take part in the turn round at all.
        if( netplay::host_session_afk( entry.first ) ) {
            continue;
        }
        // DDA MP v4.0a-128: a sleeping or busy avatar (activity in progress)
        // does not block the round either; the world turns while it rests.
        const npc *npc_ptr = av_session_npc( entry.first );
        if( npc_ptr == nullptr ) {
            // Dead or unbound avatar: it cannot act, do not block the others.
            continue;
        }
        if( npc_ptr->has_effect( effect_sleep ) || !npc_ptr->activity.is_null() ) {
            continue;
        }
        // DDA MP v4.0a-174: a player who is helping another player has already
        // given their order for this round; do not wait for a step from them.
        if( netplay::is_helping_anyone( npc_ptr ) ) {
            continue;
        }
        const auto it = av_acted_since_tick.find( entry.first );
        if( it == av_acted_since_tick.end() || !it->second ) {
            return false;
        }
    }
    return true;
}

/* DDA MP v4.0a-378: refuse another action from a session that already spent
 * its order. WAIT sets the pool to 0, but avatar_action::move, open_door and
 * steering do not require positive moves, so a direction key after the order
 * moved/opened the avatar again while the client was told to wait. Returns
 * true when the key must be dropped; the caller only refreshes the picture. */
static bool av_order_finished( int sid, npc &av )
{
    if( netplay::host_session_afk( sid ) || netplay::long_wait_active() ) {
        return false;
    }
    auto pool_it = av_move_pool.find( sid );
    if( pool_it == av_move_pool.end() ) {
        pool_it = av_move_pool.insert( { sid, av.get_speed() } ).first;
    }
    if( pool_it->second > 0 ) {
        return false;
    }
    if( !av_waiting_for_turn[sid] ) {
        av_waiting_for_turn[sid] = true;
        netplay::host_send_hover_to_sid( sid,
                                         netplay::fork_text( "Waiting for other players..." ) );
    }
    av_mark_acted( sid );
    return true;
}

/* DDA MP v4.0a-88: a session avatar did something (step or wait) since the
 * last world turn. */

void host_pump_avatar_keys()
{
    host_region_sync();
    if( netplay::mp_diag_enabled() ) {
        static auto mp_pump_last = std::chrono::steady_clock::now();
        const auto mp_pump_now = std::chrono::steady_clock::now();
        if( mp_pump_now - mp_pump_last > std::chrono::seconds( 5 ) ) {
            mp_pump_last = mp_pump_now;
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "pump keys queue=%d sessions=%d\n",
                              netplay::host_avatar_keys_pending() ? 1 : 0,
                              static_cast<int>( host_session_ids().size() ) );
                std::fclose( f );
            }
        }
    }
    // DDA MP test hook: put a corpse, a butchering tool and a disassemblable
    // item on the session avatar, so the butcher / disassembly paths can be
    // exercised end to end.
    if( const char *test_give = std::getenv( "DDA_MP_TEST_GIVE" );
        test_give != nullptr && test_give[0] != '\0' ) {
        static bool mp_test_give_done = false;
        if( !mp_test_give_done ) {
            for( int sid : host_session_ids() ) {
                npc *av = av_session_npc( sid );
                if( av != nullptr ) {
                    mp_test_give_done = true;
                    item knife( itype_id( "knife_combat" ), calendar::turn );
                    av->i_add( knife );
                    item scythe( itype_id( "blade_scythe" ), calendar::turn );
                    av->i_add( scythe );
                    // The test corner of the shelter is just below the crafting
                    // light threshold; the game's own "camp vision" effect makes
                    // the disassembly path testable without moving the avatar.
                    av->add_effect( efftype_id( "HACK_camp_vision_for_npc" ), 1_hours );
                    get_map().add_item( av->pos_bub(),
                                        item::make_corpse( mtype_id( "mon_zombie" ) ) );
                    av_send_status( sid );
                    if( mp_diag_enabled() ) {
                        if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                            std::fprintf( f, "test: gave corpse + items sid=%d\n", sid );
                            std::fclose( f );
                        }
                    }
                    break;
                }
            }
        }
    }
    // DDA MP test hook: put a revivable zombie corpse next to the session
    // avatar so the client `s` (pulp) path can be exercised. The stock GIVE
    // hook drops the corpse on the avatar's own tile, which smash cannot
    // target (it needs a direction).
    if( const char *test_corpse = std::getenv( "DDA_MP_TEST_HOST_CORPSE" );
        test_corpse != nullptr && test_corpse[0] != '\0' ) {
        static bool mp_test_corpse_done = false;
        static tripoint_bub_ms mp_test_corpse_pos;
        static auto mp_test_corpse_last =
            std::chrono::steady_clock::now() - std::chrono::seconds( 10 );
        if( !mp_test_corpse_done ) {
            for( int sid : host_session_ids() ) {
                npc *av = av_session_npc( sid );
                if( av == nullptr ) {
                    continue;
                }
                mp_test_corpse_done = true;
                mp_test_corpse_pos = av->pos_bub() + tripoint_rel_ms( 1, 0, 0 );
                item test_corpse_item = item::make_corpse( mtype_id( "mon_zombie" ) );
                // Optional pre-damage so a slow pulpability roll still finishes
                // inside a short automated run.
                if( const char *test_corpse_dmg =
                        std::getenv( "DDA_MP_TEST_CORPSE_DAMAGE" );
                    test_corpse_dmg != nullptr && test_corpse_dmg[0] != '\0' ) {
                    test_corpse_item.set_damage( std::atoi( test_corpse_dmg ) );
                }
                get_map().add_item( mp_test_corpse_pos, test_corpse_item );
                if( mp_diag_enabled() ) {
                    if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f, "test: corpse at=%d,%d sid=%d\n",
                                      mp_test_corpse_pos.x(), mp_test_corpse_pos.y(), sid );
                        std::fclose( f );
                    }
                }
                break;
            }
        } else {
            const auto mp_test_corpse_now = std::chrono::steady_clock::now();
            if( mp_test_corpse_now - mp_test_corpse_last > std::chrono::seconds( 2 ) ) {
                mp_test_corpse_last = mp_test_corpse_now;
                int corpse_damage = -1;
                bool corpse_pulped = false;
                bool corpse_present = false;
                for( const item &it : get_map().i_at( mp_test_corpse_pos ) ) {
                    if( it.is_corpse() ) {
                        corpse_present = true;
                        corpse_damage = it.damage();
                        corpse_pulped = !it.can_revive();
                        break;
                    }
                }
                std::string activity = "-";
                std::size_t backlog = 0;
                for( int sid : host_session_ids() ) {
                    npc *av = av_session_npc( sid );
                    if( av != nullptr ) {
                        activity = av->activity ? av->activity.id().str() : "-";
                        backlog = av->backlog.size();
                        break;
                    }
                }
                if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f,
                                  "test corpse tick at=%d,%d present=%d damage=%d pulped=%d activity=%s backlog=%d\n",
                                  mp_test_corpse_pos.x(), mp_test_corpse_pos.y(),
                                  corpse_present ? 1 : 0, corpse_damage,
                                  corpse_pulped ? 1 : 0, activity.c_str(),
                                  static_cast<int>( backlog ) );
                    std::fclose( f );
                }
            }
        }
    }
    // DDA MP test hook: make sure the session avatar holds a weapon so the
    // wielded-item commands (`a`, mend) can be exercised. i_add auto-wields
    // when no pocket fits the item, so only wield when it landed in a pocket.
    if( const char *test_wield = std::getenv( "DDA_MP_TEST_WIELD" );
        test_wield != nullptr && test_wield[0] != '\0' ) {
        static bool mp_test_wield_done = false;
        if( !mp_test_wield_done ) {
            for( int sid : host_session_ids() ) {
                npc *av = av_session_npc( sid );
                if( av == nullptr ) {
                    continue;
                }
                mp_test_wield_done = true;
                item it( itype_id( test_wield ), calendar::turn );
                item_location loc = av->i_add( it );
                const bool auto_wielded = av->is_armed();
                if( loc && !auto_wielded ) {
                    av->wield( loc );
                }
                const item_location now = av->get_wielded_item();
                if( mp_diag_enabled() ) {
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f,
                                      "test: wield setup %s sid=%d auto=%d "
                                      "wielding=%s armed=%d\n",
                                      test_wield, sid, auto_wielded ? 1 : 0,
                                      now ? now->typeId().str().c_str() : "none",
                                      av->is_armed() ? 1 : 0 );
                        std::fclose( f );
                    }
                }
                av_send_status( sid );
                break;
            }
        }
    }
    // DDA MP test hook: put a weapon in the session avatar's inventory without
    // wielding it, so the client `w` command can be exercised.
    if( const char *test_give_weapon = std::getenv( "DDA_MP_TEST_GIVE_WEAPON" );
        test_give_weapon != nullptr && test_give_weapon[0] != '\0' ) {
        static bool mp_test_give_weapon_done = false;
        if( !mp_test_give_weapon_done ) {
            for( int sid : host_session_ids() ) {
                npc *av = av_session_npc( sid );
                if( av == nullptr ) {
                    continue;
                }
                mp_test_give_weapon_done = true;
                // Put a bag on first, otherwise i_add auto-wields the weapon
                // (there is nowhere to carry it).
                item bag( itype_id( "backpack" ), calendar::turn );
                const std::optional<std::list<item>::iterator> worn =
                    av->wear_item( bag, false );
                item it( itype_id( test_give_weapon ), calendar::turn );
                item_location loc = av->i_add( it );
                av_send_status( sid );
                if( mp_diag_enabled() ) {
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f,
                                      "test: gave weapon %s sid=%d wear_ok=%d "
                                      "carried=%d armed=%d\n",
                                      test_give_weapon, sid, worn.has_value() ? 1 : 0,
                                      loc && !av->is_armed() ? 1 : 0,
                                      av->is_armed() ? 1 : 0 );
                        std::fclose( f );
                    }
                }
                break;
            }
        }
    }
    // DDA MP test hook: spawn a stunned hostile next to the session avatar so
    // the host-side autoattack picks a real target. The monster is removed
    // again after a few host pulses, so the test world stays clean.
    if( const char *test_spawn = std::getenv( "DDA_MP_TEST_HOST_SPAWN" );
        test_spawn != nullptr && test_spawn[0] != '\0' ) {
        static bool mp_test_spawn_done = false;
        static std::optional<tripoint_bub_ms> mp_test_spawn_pos;
        static int mp_test_spawn_ticks = 0;
        if( !mp_test_spawn_done ) {
            for( int sid : host_session_ids() ) {
                npc *av = av_session_npc( sid );
                if( av == nullptr ) {
                    continue;
                }
                mp_test_spawn_done = true;
                monster *mon = g->place_critter_at(
                                   mtype_id( test_spawn ),
                                   av->pos_bub() + tripoint_rel_ms( 1, 0, 0 ) );
                if( mon != nullptr ) {
                    mon->add_effect( efftype_id( "stunned" ), 1_hours );
                    mp_test_spawn_pos = mon->pos_bub();
                }
                if( mp_diag_enabled() ) {
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f, "test: spawned %s sid=%d\n",
                                      test_spawn, mon != nullptr ? sid : -1 );
                        std::fclose( f );
                    }
                }
                break;
            }
        } else if( mp_test_spawn_pos &&
                   ( host_session_ids().empty() || ++mp_test_spawn_ticks > 1800 ) ) {
            monster *mon = get_creature_tracker().creature_at<monster>(
                               *mp_test_spawn_pos, true );
            if( mon != nullptr && !mon->is_dead_state() ) {
                map &here = get_map();
                mon->die( &here, nullptr );
            }
            mp_test_spawn_pos.reset();
            if( mp_diag_enabled() ) {
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "test: despawned %s\n", test_spawn );
                    std::fclose( f );
                }
            }
        }
    }
    // DDA MP test hook: put the HOST avatar to work on a corpse, so a client
    // that walks up can help with the butchery.
    if( const char *test_busy = std::getenv( "DDA_MP_TEST_HOST_BUSY" );
        test_busy != nullptr && test_busy[0] != '\0' ) {
        static bool mp_test_busy_done = false;
        if( !mp_test_busy_done && !host_session_ids().empty() ) {
            mp_test_busy_done = true;
            avatar &host_u = get_avatar();
            item knife( itype_id( "knife_combat" ), calendar::turn );
            host_u.i_add( knife );
            map &here = get_map();
            here.add_item( host_u.pos_bub(), item::make_corpse( mtype_id( "mon_zombie" ) ) );
            for( item &it : here.i_at( host_u.pos_bub() ) ) {
                if( it.is_corpse() ) {
                    item_location loc( map_cursor( host_u.pos_bub() ), &it );
                    host_u.assign_activity(
                        butchery_activity_actor( butchery_data( loc, butcher_type::FULL ) ) );
                    break;
                }
            }
            if( mp_diag_enabled() ) {
                if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "test: host busy butchering at %d,%d moves=%d\n",
                                  host_u.pos_bub().x(), host_u.pos_bub().y(),
                                  host_u.activity.moves_left );
                    std::fclose( f );
                }
            }
        }
    }
    // DDA MP test hook: emit one ordinary engine message for the first bound
    // session avatar, so the localized client journal (msgid + arguments) can
    // be verified: the argument is an item name resolved on the client.
    if( const char *test_msg = std::getenv( "DDA_MP_TEST_AVATAR_MSG" );
        test_msg != nullptr && test_msg[0] != '\0' ) {
        static bool mp_test_msg_done = false;
        if( !mp_test_msg_done ) {
            for( int sid : host_session_ids() ) {
                npc *av = av_session_npc( sid );
                if( av != nullptr ) {
                    mp_test_msg_done = true;
                    av->add_msg_if_player( _( "You pick up the %s." ),
                                           item::nname( itype_id( "rock" ) ) );
                    av->add_msg_if_player( _( "You pick up the %s." ),
                                           string_format( "%d %s", 2,
                                                   item::nname( itype_id( "rock" ), 2 ) ) );
                    if( mp_diag_enabled() ) {
                        if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                            std::fprintf( f, "test: avatar engine message\n" );
                            std::fclose( f );
                        }
                    }
                    break;
                }
            }
        }
    }
    // DDA MP test hook: put the host into long wait once a session exists.
    if( const char *test_lw = std::getenv( "DDA_MP_TEST_HOST_LONGWAIT" );
        test_lw != nullptr && test_lw[0] != '\0' ) {
        static bool mp_test_lw_done = false;
        if( !mp_test_lw_done && !host_session_ids().empty() ) {
            mp_test_lw_done = true;
            netplay::set_long_wait( true );
            if( mp_diag_enabled() ) {
                if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "test: host long wait ON\n" );
                    std::fclose( f );
                }
            }
        }
    }
    // DDA MP test hook: move every bound avatar one absolute tile east a few
    // times a second, ignoring terrain. This isolates the client's mirror /
    // camera updates from pathfinding and world turns.
    if( const char *test_step = std::getenv( "DDA_MP_TEST_STEP" );
        test_step != nullptr && test_step[0] != '\0' ) {
        static int mp_test_step_left = std::atoi( test_step );
        static bool mp_test_step_started = false;
        static auto mp_test_step_last =
            std::chrono::steady_clock::now() - std::chrono::seconds( 10 );
        const auto mp_test_step_now = std::chrono::steady_clock::now();
        if( mp_test_step_left > 0 &&
            mp_test_step_now - mp_test_step_last > std::chrono::milliseconds( 500 ) ) {
            for( int sid : host_session_ids() ) {
                npc *av = av_session_npc( sid );
                if( av == nullptr ) {
                    continue;
                }
                // Give the client time to build its mirror/overmap after the
                // bind; otherwise the first steps are lost in that load.
                if( !mp_test_step_started ) {
                    mp_test_step_started = true;
                    mp_test_step_last = mp_test_step_now + std::chrono::seconds( 10 );
                    break;
                }
                // Start counting only once a session avatar is actually bound;
                // otherwise the hook burns all its steps while the client loads.
                mp_test_step_last = mp_test_step_now;
                --mp_test_step_left;
                const tripoint_abs_ms next = av->pos_abs() + tripoint_rel_ms( 1, 0, 0 );
                av->setpos( next, false );
                av_send_session_picture( sid, av->pos_bub(), av );
                av_send_status( sid );
                if( mp_diag_enabled() ) {
                    if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f, "test: step sid=%d to=%d,%d\n", sid,
                                      next.x(), next.y() );
                        std::fclose( f );
                    }
                }
                break;
            }
        }
    }
    // DDA MP test hook: make the host pass its turn without touching the OS
    // window/focus. Unlike HOST_KEYS this works in the shared bubble too, so
    // a client can walk 30-40 tiles with normal world turns.
    if( const char *test_wait = std::getenv( "DDA_MP_TEST_HOST_WAIT" );
        test_wait != nullptr && test_wait[0] != '\0' ) {
        static int mp_test_wait_left = std::atoi( test_wait );
        static auto mp_test_wait_last =
            std::chrono::steady_clock::now() - std::chrono::seconds( 10 );
        const auto mp_test_wait_now = std::chrono::steady_clock::now();
        if( mp_test_wait_left > 0 &&
            mp_test_wait_now - mp_test_wait_last > std::chrono::seconds( 2 ) ) {
            mp_test_wait_last = mp_test_wait_now;
            --mp_test_wait_left;
            // "pause" (one turn) spends the host's move pool without opening
            // the WAIT menu and without needing a passable tile.
            netplay::host_push_legacy_key( 11 );
            if( mp_diag_enabled() ) {
                if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "test: synthetic host wait\n" );
                    std::fclose( f );
                }
            }
        }
    }
    // DDA MP test hook: feed the host a movement key without touching the OS
    // window/focus, so automated runs can exercise the both-sides turn rule.
    if( const char *test_host_keys = std::getenv( "DDA_MP_TEST_HOST_KEYS" );
        test_host_keys != nullptr && test_host_keys[0] != '\0' ) {
        static int mp_test_host_left = std::atoi( test_host_keys );
        static auto mp_test_host_last =
            std::chrono::steady_clock::now() - std::chrono::seconds( 10 );
        const auto mp_test_now = std::chrono::steady_clock::now();
        bool mp_test_split = false;
        for( int sid : host_session_ids() ) {
            if( host_session_region( sid ) > 0 ) {
                mp_test_split = true;
                break;
            }
        }
        if( mp_test_split && mp_test_host_left > 0 &&
            mp_test_now - mp_test_host_last > std::chrono::seconds( 2 ) ) {
            mp_test_host_last = mp_test_now;
            --mp_test_host_left;
            netplay::host_push_legacy_key( 2 ); // RIGHT
            if( mp_diag_enabled() ) {
                if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "test: synthetic host right\n" );
                    std::fclose( f );
                }
            }
        }
    }
    // DDA MP test hook: walk the host into an adjacent session avatar, so the
    // host-side player interaction menu can be exercised without the OS
    // window. The client should be AFK, otherwise the round gate waits for its
    // order after the host spends its move.
    if( const char *test_bump = std::getenv( "DDA_MP_TEST_HOST_BUMP" );
        test_bump != nullptr && test_bump[0] != '\0' ) {
        static bool mp_test_bump_done = false;
        static auto mp_test_bump_last =
            std::chrono::steady_clock::now() - std::chrono::seconds( 10 );
        const auto mp_test_bump_now = std::chrono::steady_clock::now();
        if( !mp_test_bump_done &&
            mp_test_bump_now - mp_test_bump_last > std::chrono::seconds( 2 ) ) {
            for( int sid : host_session_ids() ) {
                npc *av = av_session_npc( sid );
                if( av == nullptr ) {
                    continue;
                }
                const int dx = av->pos_bub().x() - get_avatar().pos_bub().x();
                const int dy = av->pos_bub().y() - get_avatar().pos_bub().y();
                int code = 0;
                if( dx == 1 && dy == 0 ) {
                    code = 2; // RIGHT
                } else if( dx == -1 && dy == 0 ) {
                    code = 1; // LEFT
                } else if( dx == 0 && dy == 1 ) {
                    code = 4; // DOWN
                } else if( dx == 0 && dy == -1 ) {
                    code = 3; // UP
                }
                if( code != 0 ) {
                    mp_test_bump_last = mp_test_bump_now;
                    mp_test_bump_done = true;
                    netplay::host_push_legacy_key( code );
                    if( mp_diag_enabled() ) {
                        if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                            std::fprintf( f, "test: host bump key=%d target=%d,%d\n",
                                          code, av->pos_bub().x(), av->pos_bub().y() );
                            std::fclose( f );
                        }
                    }
                    break;
                }
            }
        }
    }
    // DDA MP test hook: make the first bound session avatar butcher a corpse,
    // so the host-side help and its top progress line can be exercised.
    if( const char *test_avbusy = std::getenv( "DDA_MP_TEST_AVATAR_BUSY" );
        test_avbusy != nullptr && test_avbusy[0] != '\0' ) {
        static bool mp_test_avbusy_done = false;
        if( !mp_test_avbusy_done ) {
            for( int sid : host_session_ids() ) {
                npc *av = av_session_npc( sid );
                if( av == nullptr ||
                    rl_dist( av->pos_bub(), get_avatar().pos_bub() ) > 1 ) {
                    continue;
                }
                mp_test_avbusy_done = true;
                item knife( itype_id( "knife_combat" ), calendar::turn );
                av->i_add( knife );
                map &here = get_map();
                here.add_item( av->pos_bub(), item::make_corpse( mtype_id( "mon_zombie" ) ) );
                for( item &it : here.i_at( av->pos_bub() ) ) {
                    if( it.is_corpse() ) {
                        item_location loc( map_cursor( av->pos_bub() ), &it );
                        av->assign_activity( butchery_activity_actor(
                                                 butchery_data( loc, butcher_type::FULL ) ) );
                        break;
                    }
                }
                if( mp_diag_enabled() ) {
                    if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f, "test: avatar busy butchering sid=%d\n", sid );
                        std::fclose( f );
                    }
                }
                break;
            }
        }
    }
    // DDA MP test hook: register the host as the helper of an adjacent busy
    // session avatar, bypassing the menu selection.
    if( const char *test_host_help = std::getenv( "DDA_MP_TEST_HOST_HELP" );
        test_host_help != nullptr && test_host_help[0] != '\0' ) {
        static bool mp_test_host_help_done = false;
        if( !mp_test_host_help_done && !is_helping_anyone( &get_avatar() ) ) {
            for( int sid : host_session_ids() ) {
                npc *av = av_session_npc( sid );
                if( av == nullptr ||
                    rl_dist( av->pos_bub(), get_avatar().pos_bub() ) > 1 ||
                    !mp_helpable_activity( av->activity ) ) {
                    continue;
                }
                mp_test_host_help_done = true;
                mp_register_help( get_avatar(), *av );
                if( mp_diag_enabled() ) {
                    if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f, "test: host help registered sid=%d\n", sid );
                        std::fclose( f );
                    }
                }
                break;
            }
        }
    }
    netplay::sid_key sk;
    int mp_steps = 0;
    bool mp_any_key = false;
    while( netplay::host_pop_sid_key( sk ) ) {
        mp_any_key = true;
        // DDA MP v4.0a-90: with long wait the step is refunded, so a queued
        // burst could move the avatar many tiles in one pump. Keep the burst
        // to one step per pump; the input loop calls this ~100/s.
        if( netplay::host_session_afk( sk.sid ) && ++mp_steps > 1 ) {
            netplay::host_put_back_sid_key( sk );
            break;
        }
        // Never gate on the "waiting" hint flag: it must only suppress repeated
        // messages. Gating on it deadlocked both sides (host waits for the
        // client's order, the client's keys were being ignored).
        const auto it = av_sid_to_npc.find( sk.sid );
        if( it == av_sid_to_npc.end() ) {
            if( av_session_avatar_flow.find( sk.sid ) == av_session_avatar_flow.end() ) {
                // DDA MP v4.0a-226: this session never started the avatar
                // flow, so a game key can only be an attempt to drive the
                // host (the old v3.x watcher behaviour). Kick it; the client
                // shows the reason and returns to the main menu.
                netplay::host_kick_session(
                    sk.sid,
                    "The host removed this client: bind a character before sending game input." );
            } else if( netplay::mp_diag_enabled() ) {
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "key dropped unbound sid=%d (avatar flow pending)\n", sk.sid );
                    std::fclose( f );
                }
            }
            continue;
        }
        shared_ptr_fast<npc> npc_ptr = av_find_npc( it->second );
        if( !av_npc_alive( npc_ptr ) ) {
            av_sid_to_npc.erase( it );
            av_acted_since_tick.erase( sk.sid );
            continue;
        }
        av_speed_cache[sk.sid] = npc_ptr->get_speed();
        // DDA MP v4.0a-142: run the whole key in the avatar's own region, so
        // get_map(), pos_bub() and the snapshot builder all describe the
        // player's bubble. The scope restores the host on every exit path.
        region_scope scope( sk.sid );
        const std::string act = mp_key_action( sk.code );
        if( netplay::mp_diag_enabled() ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "key sid=%d code=%u act=%s pos=%d,%d moves=%d pool=%d\n",
                              sk.sid, sk.code, act.c_str(),
                              npc_ptr->pos_bub().x(), npc_ptr->pos_bub().y(),
                              npc_ptr->get_moves(),
                              av_move_pool.count( sk.sid ) ? av_move_pool[sk.sid] : -1 );
                std::fclose( f );
            }
        }
        // DDA MP v4.0a-128: any key wakes a sleeping avatar / cancels its
        // current activity, like the stock game's "get up" handling.
        if( npc_ptr->has_effect( effect_sleep ) || !npc_ptr->activity.is_null() ) {
            npc_ptr->cancel_activity();
            if( npc_ptr->has_effect( effect_sleep ) ) {
                npc_ptr->remove_effect( effect_sleep );
            }
            netplay::host_send_event_to_sid(
                sk.sid, _( "You wake up." ), static_cast<int>( m_info ) );
            av_send_session_picture( sk.sid, npc_ptr->pos_bub(), npc_ptr.get() );
            continue;
        }
        if( act == "WAIT" ) {
            // Pass the turn: spend the pool, mark the order, refresh the picture.
            av_mark_acted( sk.sid );
            av_move_pool[sk.sid] = 0;
            netplay::host_send_hover_to_sid( sk.sid, "" );
            av_send_session_picture( sk.sid, av_session_center( sk.sid ), npc_ptr.get() );
            continue;
        }
        static const std::map<std::string, tripoint_rel_ms> dirs = {
            { "LEFT",  tripoint_rel_ms( -1, 0, 0 ) },
            { "RIGHT", tripoint_rel_ms( 1, 0, 0 ) },
            { "UP",    tripoint_rel_ms( 0, -1, 0 ) },
            { "DOWN",  tripoint_rel_ms( 0, 1, 0 ) },
            { "LEFTUP",   tripoint_rel_ms( -1, -1, 0 ) },
            { "LEFTDOWN", tripoint_rel_ms( -1, 1, 0 ) },
            { "RIGHTUP",  tripoint_rel_ms( 1, -1, 0 ) },
            { "RIGHTDOWN", tripoint_rel_ms( 1, 1, 0 ) },
        };
        const auto dir_it = dirs.find( act );
        if( dir_it == dirs.end() ) {
            continue; // CONFIRM and unknown codes: swallow
        }
        map &here = get_map();
        // DDA MP diag: per-step timing by distance вЂ” the far-roaming client
        // slowdown needs facts about which stage grows with distance.
        const auto mp_t0 = std::chrono::steady_clock::now();
        auto mp_ms_since = []( const std::chrono::steady_clock::time_point &t ) {
            return static_cast<long long>(
                       std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t ).count() );
        };
        // DDA MP v4.0a-2: the avatar roams the world like the host player
        // does, so keep the reality bubble anchored around it (the same way
        // the engine anchors it around the player after a move). This also
        // re-activates an avatar the bubble had scrolled away from. Light
        // mode: only the cheap shifts run, no cache/spawn work вЂ” a burst of
        // client steps must not pay the full anchor price on every step.
        g->mp_anchor_map_on( *npc_ptr, true );
        const long long mp_anchor_ms = mp_ms_since( mp_t0 );
        const tripoint_bub_ms mp_from = npc_ptr->pos_bub();
        const tripoint_bub_ms dst = mp_from + dir_it->second;
        // DDA MP v4.0a-255: drop a stale in_vehicle flag restored from a
        // client profile (no vehicle at this tile on the host map). Without
        // this every step is refused with the "use the vehicle controls"
        // message and ^ says "You can't drive here."
        av_fix_vehicle_state( *npc_ptr );
        // DDA MP v4.0a-132: driving. The movement keys steer/thrust the
        // vehicle instead of moving the avatar on foot.
        bool mp_drive_acted = false;
        if( npc_ptr->controlling_vehicle ) {
            if( const optional_vpart_position vp = here.veh_at( npc_ptr->pos_bub() ) ) {
                const tripoint_abs_ms vp_before = vp->vehicle().pos_abs();
                const int vel_before = vp->vehicle().velocity;
                const std::size_t mp_drive_msg_before = Messages::generation();
                const bool mp_steering = dir_it->second.x() != 0;
                // DDA MP v4.0a-378: steering spends the driver's moves, so a
                // finished order must not steer the car again. Acceleration
                // and braking stay allowed (they pass no turn).
                if( mp_steering && av_order_finished( sk.sid, *npc_ptr ) ) {
                    av_send_session_picture( sk.sid, npc_ptr->pos_bub(), npc_ptr.get() );
                    break;
                }
                const int mp_moves_before = npc_ptr->get_moves();
                vp->vehicle().pldrive( here, *npc_ptr, dir_it->second.x(),
                                       dir_it->second.y(), 0 );
                const int mp_moves_after = npc_ptr->get_moves();
                // DDA MP v4.0a-274: pldrive can report steering/engine
                // failures through the global log; relay those lines to the
                // driver instead of leaving them only on the host screen.
                host_forward_new_messages( sk.sid, mp_drive_msg_before );
                // DDA MP v4.0a-278: mirror the host's move costs. pldrive
                // spends the driver's moves only when steering; acceleration
                // and braking just move the cruise target. Ending the turn on
                // every speed change made each keypress advance the world one
                // turn. The player sets the speed first and then passes the
                // turn (TAB/autoattack with no target, or WAIT), exactly like
                // the host, and only then does the car move.
                if( mp_steering ) {
                    av_move_pool[sk.sid] = std::max( 0, mp_moves_after );
                    npc_ptr->set_moves( av_move_pool[sk.sid] );
                    mp_drive_acted = av_move_pool[sk.sid] <= 0;
                    if( mp_drive_acted ) {
                        av_mark_acted( sk.sid );
                    }
                }
                // Acceleration must leave the round pool untouched: writing
                // 0 here (even without av_mark_acted) made host_round_done()
                // treat the order as finished, so the very first UP still
                // advanced a world turn.
                const int mp_pool_now = av_move_pool.count( sk.sid ) ?
                                        av_move_pool[sk.sid] : -1;
                mp_ctrl_log( string_format(
                                 "drive sid=%d dir=%d,%d steer=%d veh=%d,%d->%d,%d vel=%d->%d av=%d,%d in=%d pool=%d acted=%d moves=%d->%d",
                                 sk.sid, dir_it->second.x(), dir_it->second.y(),
                                 mp_steering ? 1 : 0,
                                 vp_before.x(), vp_before.y(),
                                 vp->vehicle().pos_abs().x(), vp->vehicle().pos_abs().y(),
                                 vel_before, vp->vehicle().velocity,
                                 npc_ptr->pos_bub().x(), npc_ptr->pos_bub().y(),
                                 npc_ptr->in_vehicle ? 1 : 0,
                                 mp_pool_now, mp_drive_acted ? 1 : 0,
                                 mp_moves_before, mp_moves_after ) );
            } else {
                mp_ctrl_log( string_format( "drive sid=%d no-veh av=%d,%d drv=1",
                                            sk.sid, npc_ptr->pos_bub().x(),
                                            npc_ptr->pos_bub().y() ) );
            }
            if( mp_drive_acted && !netplay::host_session_afk( sk.sid ) &&
                !netplay::long_wait_active() ) {
                av_waiting_for_turn[sk.sid] = true;
                netplay::host_send_hover_to_sid( sk.sid, netplay::fork_text( "Waiting for other players..." ) );
            } else {
                netplay::host_send_hover_to_sid( sk.sid, "" );
            }
            av_send_session_picture( sk.sid, npc_ptr->pos_bub(), npc_ptr.get() );
            break;
        }
        // DDA MP v4.0a-257: do not refuse walking while `in_vehicle`. A tile
        // with a boardable vehicle part (a trash can cart, a car trunk, ...)
        // boards the avatar when it steps on; the old refusal then trapped it
        // with "use the vehicle controls" even when the part has no controls.
        // The engine's npc::move_to already unboards the old tile and boards
        // the new one, exactly like the host player's walk.
        // DDA MP v4.0a-116: walking into a creature is a melee attack, the
        // same rule game::plmove applies (a blocked step would silently drop
        // the key). The attack spends the avatar's own attack cost; the
        // netplay pool follows the engine's move points after the swing.
        {
            Creature *cr = get_creature_tracker().creature_at( dst );
            if( cr != nullptr && cr != npc_ptr.get() ) {
                // DDA MP v4.0a-176: stepping into another player opens the
                // interaction menu on the client instead of attacking.
                if( mp_is_player_creature( cr ) ) {
                    std::string payload = cr->get_name();
                    payload += '\x1f';
                    const Character *who = dynamic_cast<const Character *>( cr );
                    if( who != nullptr && mp_helpable_activity( who->activity ) ) {
                        payload += mp_help_activity_msgid( who->activity );
                    }
                    netplay::host_send_event_to_sid( sk.sid, payload,
                                                     netplay::EVENT_PLAYER );
                    av_send_session_picture( sk.sid, npc_ptr->pos_bub(), npc_ptr.get() );
                    break;
                }
                auto pool_it = av_move_pool.find( sk.sid );
                if( pool_it == av_move_pool.end() ) {
                    pool_it = av_move_pool.insert( { sk.sid, npc_ptr->get_speed() } ).first;
                }
                if( pool_it->second <= 0 && !netplay::host_session_afk( sk.sid ) &&
        !netplay::long_wait_active() ) {
                    if( !av_waiting_for_turn[sk.sid] ) {
                        av_waiting_for_turn[sk.sid] = true;
                        netplay::host_send_hover_to_sid( sk.sid, netplay::fork_text( "Waiting for other players..." ) );
                    }
                    av_mark_acted( sk.sid );
                    break;
                }
                const int hp_before = cr->get_hp();
                bool attacked = false;
                if( monster *mon = dynamic_cast<monster *>( cr ) ) {
                    attacked = npc_ptr->melee_attack( *mon, true );
                } else if( npc *other = dynamic_cast<npc *>( cr ) ) {
                    if( other->is_enemy() ) {
                        attacked = npc_ptr->melee_attack( *other, true );
                        other->make_angry();
                    } else {
                        // DDA MP v4.0a-188: a common NPC opens the client's
                        // inspection menu instead of a bump message. Dialogue
                        // and trade still need a dedicated network protocol.
                        const tripoint_rel_ms rel = dst - npc_ptr->pos_bub();
                        netplay::host_send_event_to_sid(
                            sk.sid,
                            string_format( "%s\x1f%d\x1f%d", other->get_name(),
                                           rel.x(), rel.y() ),
                            netplay::EVENT_NPC );
                        av_send_session_picture( sk.sid, npc_ptr->pos_bub(), npc_ptr.get() );
                        break;
                    }
                }
                if( attacked ) {
                    const int hp_after = cr->is_dead_state() ? 0 : cr->get_hp();
                    if( cr->is_dead_state() ) {
                        netplay::host_send_event_fmt_to_sid(
                            sk.sid, "The %s dies!", { mp_creature_arg( cr ) },
                            static_cast<int>( m_good ) );
                    } else if( hp_after < hp_before ) {
                        netplay::host_send_event_fmt_to_sid(
                            sk.sid, "You hit %1$s for %2$d damage.",
                            { mp_creature_arg( cr ),
                              std::to_string( hp_before - hp_after ) },
                            static_cast<int>( m_good ) );
                    } else {
                        netplay::host_send_event_fmt_to_sid(
                            sk.sid, "You miss.", {},
                            static_cast<int>( m_info ) );
                    }
                    av_move_pool[sk.sid] = std::max( 0, npc_ptr->get_moves() );
                    npc_ptr->set_moves( av_move_pool[sk.sid] );
                    av_mark_acted( sk.sid );
                    if( av_move_pool[sk.sid] <= 0 && !netplay::host_session_afk( sk.sid ) &&
        !netplay::long_wait_active() ) {
                        av_waiting_for_turn[sk.sid] = true;
                        netplay::host_send_hover_to_sid( sk.sid, netplay::fork_text( "Waiting for other players..." ) );
                    } else {
                        netplay::host_send_hover_to_sid( sk.sid, "" );
                    }
                    av_send_session_picture( sk.sid, npc_ptr->pos_bub(), npc_ptr.get() );
                } else {
                    netplay::host_send_event_fmt_to_sid(
                        sk.sid, "You bump into the %s!", { mp_creature_arg( cr ) },
                        static_cast<int>( m_info ) );
                }
                break;
            }
        }
        // DDA MP v4.0a-118: bumping a closed door opens it, exactly like the
        // host player's walk. Without this the client's move was swallowed by
        // can_move_to() and doors could not be used at all.
        {
            const bool inside = !here.is_outside( npc_ptr->pos_bub() );
            if( here.open_door( *npc_ptr, dst, inside, /*check_only=*/true ) ) {
                // DDA MP v4.0a-378: opening a door spends moves, so it is an
                // action too; a finished order must not open another door.
                if( av_order_finished( sk.sid, *npc_ptr ) ) {
                    av_send_session_picture( sk.sid, npc_ptr->pos_bub(), npc_ptr.get() );
                    break;
                }
                const std::size_t mp_open_msg_before = Messages::generation();
                if( here.open_door( *npc_ptr, dst, inside, /*check_only=*/false ) ) {
                    const int mp_open_cost = to_moves<int>( 1_seconds );
                    auto pool_it = av_move_pool.find( sk.sid );
                    if( pool_it == av_move_pool.end() ) {
                        pool_it = av_move_pool.insert( { sk.sid, npc_ptr->get_speed() } ).first;
                    }
                    pool_it->second = std::max( 0, pool_it->second - mp_open_cost );
                    npc_ptr->set_moves( pool_it->second );
                    av_mark_acted( sk.sid );
                    netplay::host_send_event_to_sid(
                        sk.sid, _( "You open the door." ), static_cast<int>( m_info ) );
                    if( pool_it->second <= 0 && !netplay::host_session_afk( sk.sid ) &&
        !netplay::long_wait_active() ) {
                        av_waiting_for_turn[sk.sid] = true;
                        netplay::host_send_hover_to_sid( sk.sid, netplay::fork_text( "Waiting for other players..." ) );
                    } else {
                        netplay::host_send_hover_to_sid( sk.sid, "" );
                    }
                    // DDA MP v4.0a-378: engine lines from the door belong to
                    // the client that opened it, in a shared bubble too.
                    mp_forward_new_messages( sk.sid, mp_open_msg_before );
                    av_send_session_picture( sk.sid, npc_ptr->pos_bub(), npc_ptr.get() );
                }
                break;
            }
        }
        // DDA MP v4.0a-363: route the session avatar through the same
        // avatar_action::move + game::walk_move path as the host player.
        {
            const tripoint_rel_ms mp_step = dst - npc_ptr->pos_bub();
            auto pool_it = av_move_pool.find( sk.sid );
            if( pool_it == av_move_pool.end() ) {
                pool_it = av_move_pool.insert( { sk.sid, npc_ptr->get_speed() } ).first;
            }
            // DDA MP v4.0a-378: avatar_action::move does not require positive
            // moves, so without this a direction key after WAIT walked the
            // avatar again while the host still waited for the round.
            if( av_order_finished( sk.sid, *npc_ptr ) ) {
                av_send_session_picture( sk.sid, npc_ptr->pos_bub(), npc_ptr.get() );
                break;
            }
            npc_ptr->set_moves( pool_it->second );
            const int mp_moves_before = npc_ptr->get_moves();
            const tripoint_bub_ms mp_from = npc_ptr->pos_bub();
            const bool mp_to_deep = here.has_flag( ter_furn_flag::TFLAG_DEEP_WATER, dst );
            const bool mp_was_mounted = npc_ptr->is_mounted();
            tripoint_abs_ms mp_drag_before = tripoint_abs_ms::invalid;
            if( npc_ptr->get_grab_type() == object_type::VEHICLE ) {
                if( const optional_vpart_position drag_vp =
                        here.veh_at( npc_ptr->pos_bub() + npc_ptr->grab_point ) ) {
                    mp_drag_before = drag_vp->vehicle().pos_abs();
                }
            }
            const std::size_t mp_walk_msg_before = Messages::generation();
            mp_prompt_scope mp_ps( sk.sid );
            const bool mp_moved = avatar_action::move( *npc_ptr, here, mp_step );
            // DDA MP test hook: a plain global line produced by a client walk
            // must reach that client even when both players share a bubble.
            if( const char *test_global = std::getenv( "DDA_MP_TEST_WALK_MSG" );
                test_global != nullptr && test_global[0] != '\0' ) {
                add_msg( "WALKCLIENTMSG" );
            }
            // DDA MP v4.0a-378: relay the engine's walk lines ("You fall
            // down!", terrain notes) to the walking client and drop them from
            // the host's log — in a shared bubble they used to end up there.
            mp_forward_new_messages( sk.sid, mp_walk_msg_before );
            const int mp_spent = std::max( 0, mp_moves_before - npc_ptr->get_moves() );
            pool_it->second = std::max( 0, npc_ptr->get_moves() );
            if( netplay::host_session_afk( sk.sid ) ) {
                pool_it->second += mp_spent;
            }
            npc_ptr->set_moves( pool_it->second );
            av_mark_acted( sk.sid );
            if( mp_to_deep && mp_was_mounted && !mp_moved ) {
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f, "test mount swim blocked sid=%d dst=%d,%d\n",
                                  sk.sid, dst.x(), dst.y() );
                    std::fclose( f );
                }
            } else if( mp_to_deep && mp_moved && npc_ptr->pos_bub() != mp_from ) {
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f,
                                  "test swim move sid=%d from=%d,%d to=%d,%d cost=%d "
                                  "swimming=%d underwater=%d oxygen=%d\n",
                                  sk.sid, mp_from.x(), mp_from.y(),
                                  npc_ptr->pos_bub().x(), npc_ptr->pos_bub().y(),
                                  mp_spent, npc_ptr->is_swimming ? 1 : 0,
                                  npc_ptr->is_underwater() ? 1 : 0, npc_ptr->oxygen );
                    std::fclose( f );
                }
            }
            if( std::getenv( "DDA_MP_TEST_VEHICLE_DRAG" ) != nullptr &&
                mp_drag_before != tripoint_abs_ms::invalid ) {
                tripoint_abs_ms after = mp_drag_before;
                if( const optional_vpart_position drag_vp =
                        here.veh_at( npc_ptr->pos_bub() + npc_ptr->grab_point ) ) {
                    after = drag_vp->vehicle().pos_abs();
                }
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f,
                                  "test vehicle drag step sid=%d moved=%d av=%d,%d "
                                  "veh_from=%d,%d veh_to=%d,%d grab=%d,%d\n",
                                  sk.sid, mp_moved ? 1 : 0, npc_ptr->pos_bub().x(),
                                  npc_ptr->pos_bub().y(), mp_drag_before.x(),
                                  mp_drag_before.y(), after.x(), after.y(),
                                  npc_ptr->grab_point.x(), npc_ptr->grab_point.y() );
                    std::fclose( f );
                }
            }
            g->mp_anchor_map_on( *npc_ptr, true );
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f,
                              "srv walk sid=%d from=%d,%d to=%d,%d moved=%d spent=%d "
                              "pool=%d act=%s\n",
                              sk.sid, mp_from.x(), mp_from.y(),
                              npc_ptr->pos_bub().x(), npc_ptr->pos_bub().y(),
                              mp_moved ? 1 : 0, mp_spent, pool_it->second,
                              act.c_str() );
                std::fclose( f );
            }
            if( pool_it->second <= 0 && !netplay::host_session_afk( sk.sid ) &&
                !netplay::long_wait_active() ) {
                av_waiting_for_turn[sk.sid] = true;
                netplay::host_send_hover_to_sid( sk.sid, netplay::fork_text( "Waiting for other players..." ) );
            } else {
                netplay::host_send_hover_to_sid( sk.sid, "" );
            }
            av_send_session_picture( sk.sid, npc_ptr->pos_bub(), npc_ptr.get() );
            av_send_status( sk.sid );
            break;
        }
    }
    // DDA MP v4.0a-2: when the burst is over, hand the bubble back to the
    // host player so its own turn machinery (input, rendering, do_turn) always
    // runs vanilla. DDA MP v4.0a-138: always restore it вЂ” leaving the bubble
    // on a client while more keys were queued made the host render its own
    // screen from the client's POV, so the host player could fall outside the
    // bubble and disappear for a frame.
    if( mp_any_key ) {
        mp_mark_host_view_dirty();
    }
    g->mp_anchor_map_on( get_avatar() );
}

/* DDA MP v4.0a-8: raw key=value character data for the client's own sidebar.
 * The host only reads values; layout, labels and bars are the client's job, so
 * the client can restyle the panel without any host changes. */
static std::string build_character_sheet( npc &av )
{    std::string s;
    auto add = [&]( const char *k, int v ) {
        s += k;
        s += '=';
        s += std::to_string( v );
        s += '\n';
    };
    auto add_str = [&]( const char *k, const std::string &v ) {
        s += k;
        s += '=';
        s += v;
        s += '\n';
    };
    add_str( "name", av.get_name() );
    add( "hp", av.get_hp() );
    add( "hp_max", av.get_hp_max() );
    add( "stam", av.get_stamina() );
    add( "stam_max", av.get_stamina_max() );
    add( "pain", av.get_pain() );
    add( "sleepy", av.get_sleepiness() );
    add( "hunger", av.get_hunger() );
    add( "thirst", av.get_thirst() );
    add( "str", av.get_str() );
    add( "dex", av.get_dex() );
    add( "int", av.get_int() );
    add( "per", av.get_per() );
    add( "speed", av.get_speed() );
    add( "moves", av.get_moves() );
    add( "morale", av.get_morale_level() );
    // Body parts: current/maximum HP, the same rows the vanilla sidebar lists.
    {
        static const std::pair<const char *, const char *> parts[] = {
            { "head", "head" }, { "torso", "torso" },
            { "arm_l", "arm_l" }, { "arm_r", "arm_r" },
            { "leg_l", "leg_l" }, { "leg_r", "leg_r" },
        };
        for( const auto &pr : parts ) {
            const bodypart_id bp( pr.second );
            s += "hp_";
            s += pr.first;
            s += '=';
            s += std::to_string( av.get_part_hp_cur( bp ) );
            s += '/';
            s += std::to_string( av.get_part_hp_max( bp ) );
            s += '\n';
        }
    }
    // Active effects (ids) вЂ” the client shows them as a list.
    {
        std::string eff;
        for( const effect &e : av.get_effects() ) {
            if( !eff.empty() ) {
                eff += ';';
            }
            eff += e.get_id().str();
        }
        add_str( "effects", eff );
    }
    const item_location wielded = av.get_wielded_item();
    add_str( "wield", wielded ? wielded->tname() : std::string() );
    add( "wear", static_cast<int>( av.worn.size() ) );
    // World turn, so the client can age its message log in game time.
    add( "turn", to_turn<int>( calendar::turn ) );
    return s;
}

/* DDA MP v4.0a-9: render the host's real sidebar (the player's current panel
 * layout) for an arbitrary character вЂ” here the client's avatar NPC вЂ” into a
 * cell grid, so the client can show exactly the host's panels for its own
 * character (same widgets, same options, same mods). */
#if defined(TILES)
static void build_sidebar_snapshot( sidebar_frame &out, Character &who,
                                     int max_cols = 0, int max_rows = 0 )
{
    panel_manager &mgr = panel_manager::get_manager();
    const std::vector<window_panel> &panels = mgr.get_current_layout().panels();
    int width = 0;
    for( const window_panel &p : panels ) {
        if( p.render() && p.get_width() > width ) {
            width = p.get_width();
        }
    }
    if( width <= 0 ) {
        return;
    }
    if( max_cols > 0 ) {
        width = std::min( width, max_cols );
    }
    const int height = max_rows > 0 ? std::min( TERMY, max_rows ) : TERMY;
    out.width = width;
    out.height = height;
    out.cells.assign( static_cast<size_t>( width ) * height, sidebar_cell() );
    int y = 0;
    for( const window_panel &p : panels ) {
        if( !p.render() ) {
            continue;
        }
        // The message-log panel (height -2) mirrors the host's own log; a
        // remote player must not see the host's messages. The critter list is
        // likewise computed around the host player.
        if( p.get_height() == -2 ) {
            continue;
        }
        {
            const std::string mp_wid = p.get_widget().str();
            if( mp_wid.find( "monster" ) != std::string::npos ||
                mp_wid.find( "creature" ) != std::string::npos ||
                mp_wid.find( "critter" ) != std::string::npos ||
                mp_wid.find( "npc" ) != std::string::npos ) {
                continue;
            }
        }
        int h = p.get_height();
        h = std::min( h, height - y );
        if( h <= 0 ) {
            break;
        }
        if( p.toggle ) {
            catacurses::window w = catacurses::newwin( h, p.get_width(), point( 0, 0 ) );
            werase( w );
            p.draw( { who, w, p.get_widget() } );
            cata_cursesport::WINDOW *raw = w.get<cata_cursesport::WINDOW>();
            for( int yy = 0; yy < h && y + yy < height; yy++ ) {
                for( int xx = 0; xx < p.get_width() && xx < width; xx++ ) {
                    const cata_cursesport::cursecell &cc = raw->line[yy].chars[xx];
                    sidebar_cell &dst = out.cells[static_cast<size_t>( y + yy ) * width + xx];
                    dst.text = cc.ch;
                    dst.color = static_cast<int>( cc.FG );
                }
            }
        }
        y += h;
    }
}
#endif

/* DDA MP v4.0a-9: push the status payloads (character sheet + rendered
 * sidebar) for one session's avatar. Used on join and once per world turn. */
/* DDA MP v4.0a-12: minimap tiles are drawn from the base-colour index (the
 * same 0..15 encoding the client's cells use), so map nc_color here. */
static int mp_base_color_index( nc_color c )
{
    static const nc_color base16[] = {
        c_black, c_red, c_green, c_brown, c_blue, c_magenta, c_cyan,
        c_light_gray, c_dark_gray, c_light_red, c_light_green, c_yellow,
        c_light_blue, c_pink, c_light_cyan, c_white
    };
    for( int i = 0; i < 16; i++ ) {
        if( c == base16[i] ) {
            return i;
        }
    }
    return 8; // dark gray fallback
}

/* DDA MP v4.1: give every item the session avatar carries a stable id. The id
 * rides in the item's own variables, so it survives serialization into the
 * client's mirror and the client can name the exact host item while acting.
 * "mp_uid" is excluded from item stacking (item.cpp), so tagging never changes
 * whether two items merge.
 *
 * DDA MP v4.0a-357: use the engine's persisted item::uid() (copy-safe and
 * unique across save/load) and repair duplicates. item::split() and item
 * copies keep the old custom var, so the second copy of a stack used to keep
 * the original mp_uid and every later action could address the wrong half. */
static void mp_tag_character_items( Character &who )
{
    static const unsigned long long salt = static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count() );
    static unsigned long long seq = 0;
    std::unordered_set<std::string> seen;
    const auto fresh_uid = [&]() {
        return string_format( "mp.%llx.%llu", salt, ++seq );
    };
    std::function<void( item_location )> tag = [&]( item_location loc ) {
        if( !loc ) {
            return;
        }
        const int64_t engine_uid = loc->uid().get_value();
        std::string uid = loc->get_var( "mp_uid", std::string() );
        if( uid.empty() || seen.find( uid ) != seen.end() ) {
            uid = engine_uid > 0 ? std::to_string( engine_uid ) : fresh_uid();
            loc->set_var( "mp_uid", uid );
        }
        seen.insert( uid );
        for( item *child : loc->get_contents().all_items_top() ) {
            if( child != nullptr ) {
                tag( item_location( loc, child ) );
            }
        }
    };
    for( item *it : who.inv_dump() ) {
        if( it == nullptr ) {
            continue;
        }
        tag( who.is_wielding( *it ) ? who.get_wielded_item() : item_location( who, it ) );
    }
}

static void mp_tag_avatar_items( npc &av )
{
    mp_tag_character_items( av );
}

/* DDA MP v4.0a-358: remote trade rows (ground, vehicle cargo and shop-zone
 * items) carry mp_uid tags exactly like inventory items. One tagger per trade
 * list keeps the ids unique across the character, map and vehicle sources. */
static std::string mp_remote_trade_uid( item_location loc,
                                        std::unordered_set<std::string> &seen,
                                        unsigned long long &seq )
{
    if( !loc ) {
        return std::string();
    }
    std::string uid = loc->get_var( "mp_uid", std::string() );
    if( uid.empty() || seen.find( uid ) != seen.end() ) {
        const int64_t engine_uid = loc->uid().get_value();
        std::string candidate = engine_uid > 0 ? std::to_string( engine_uid ) : std::string();
        if( candidate.empty() || seen.find( candidate ) != seen.end() ) {
            candidate = string_format( "mp.remote.%llu", ++seq );
        }
        uid = candidate;
        loc->set_var( "mp_uid", uid );
    }
    seen.insert( uid );
    for( item *child : loc->get_contents().all_items_top() ) {
        if( child != nullptr ) {
            mp_remote_trade_uid( item_location( loc, child ), seen, seq );
        }
    }
    return uid;
}

struct mp_remote_trade_row {
    bool trader_side = false;
    item_location loc;
    std::string uid;
    int unit_price = 0;
};

static std::vector<mp_remote_trade_row> mp_collect_trade_remote( npc &av, npc &who )
{
    map &here = get_map();
    std::unordered_set<std::string> seen;
    unsigned long long seq = 0;
    std::vector<mp_remote_trade_row> rows;
    std::set<tripoint_bub_ms> you_tiles;
    std::set<tripoint_bub_ms> trader_tiles;

    const auto reachable = [&here]( const tripoint_bub_ms & from,
                                    const tripoint_bub_ms & to ) {
        return from == to ||
               here.clear_path( from, to, rl_dist( from, to ), 1, 100 );
    };
    for( const tripoint_bub_ms &p : closest_points_first( av.pos_bub(), 1 ) ) {
        if( reachable( av.pos_bub(), p ) ) {
            you_tiles.insert( p );
        }
    }
    // Vanilla offers cargo from every friendly vehicle on the current map.
    for( const wrapped_vehicle &wv : here.get_vehicles() ) {
        if( wv.v != nullptr && wv.v->owner == your_fac ) {
            for( const tripoint_abs_ms &veh_pt : wv.v->get_points() ) {
                you_tiles.insert( here.get_bub( veh_pt ) );
            }
        }
    }
    if( who.is_shopkeeper() ) {
        add_fallback_zone( who );
        zone_manager &zmgr = zone_manager::get_manager();
        for( const tripoint_bub_ms &p : zmgr.get_point_set_loot(
                 who.pos_abs(), PICKUP_RANGE, who.get_fac_id() ) ) {
            trader_tiles.insert( p );
        }
    } else if( !who.is_player_ally() ) {
        for( const tripoint_bub_ms &p : closest_points_first( who.pos_bub(), 1 ) ) {
            if( reachable( who.pos_bub(), p ) ) {
                trader_tiles.insert( p );
            }
        }
    }

    const auto add_loc = [&]( bool trader_side, item_location loc ) {
        if( !loc || static_cast<int>( rows.size() ) >= 80 ) {
            return;
        }
        if( !loc->made_of( phase_id::SOLID ) || loc->is_frozen_liquid() ||
            loc->has_var( VAR_TRADE_IGNORE ) ) {
            return;
        }
        Character &side = trader_side ? static_cast<Character &>( who ) :
                          static_cast<Character &>( av );
        if( !loc->is_owned_by( side ) ) {
            return;
        }
        const int unit = trader_side
                         ? npc_trading::trading_price_player_buys( av, who, { loc, 1 } )
                         : npc_trading::trading_price_player_sells( av, who, { loc, 1 } );
        if( unit < 0 ) {
            return;
        }
        const std::string uid = mp_remote_trade_uid( loc, seen, seq );
        if( uid.empty() ) {
            return;
        }
        rows.push_back( { trader_side, loc, uid, unit } );
    };
    const auto add_tile = [&]( bool trader_side, const tripoint_bub_ms & p ) {
        for( item &it : here.i_at( p ) ) {
            add_loc( trader_side,
                     item_location( map_cursor( here.get_abs( p ) ), &it ) );
        }
        const optional_vpart_position vp = here.veh_at( p );
        if( vp ) {
            const std::optional<vpart_reference> cargo = vp.cargo();
            if( cargo ) {
                vehicle &veh = cargo->vehicle();
                vehicle_cursor cursor( veh, cargo->part_index() );
                vehicle_stack stack = cargo->items();
                for( item &it : stack ) {
                    add_loc( trader_side, item_location( cursor, &it ) );
                }
            }
        }
    };
    for( const tripoint_bub_ms &p : you_tiles ) {
        add_tile( false, p );
    }
    for( const tripoint_bub_ms &p : trader_tiles ) {
        add_tile( true, p );
    }
    return rows;
}

static item_location mp_find_trade_uid_recursive( item_location loc,
        const std::string &uid )
{
    if( !loc ) {
        return item_location();
    }
    if( loc->get_var( "mp_uid", std::string() ) == uid ) {
        return loc;
    }
    for( item *child : loc->get_contents().all_items_top() ) {
        if( child != nullptr ) {
            item_location found = mp_find_trade_uid_recursive(
                                      item_location( loc, child ), uid );
            if( found ) {
                return found;
            }
        }
    }
    return item_location();
}

/* DDA MP v4.0a-358: resolve a host-side trade row that is not in either
 * character's inventory: player ground/owned-vehicle items or the trader's
 * shop-zone/vehicle stock. */
static item_location mp_find_trade_remote_uid( npc &av, npc &who,
        bool trader_side, const std::string &uid )
{
    map &here = get_map();
    std::set<tripoint_bub_ms> tiles;
    const auto reachable = [&here]( const tripoint_bub_ms & from,
                                    const tripoint_bub_ms & to ) {
        return from == to ||
               here.clear_path( from, to, rl_dist( from, to ), 1, 100 );
    };
    // Both sides are searched: the client's uid is unique and a trader-side
    // item can sit on a tile adjacent to the avatar as well. The side only
    // decides pricing in the commit, not where to look up the item.
    for( const tripoint_bub_ms &p : closest_points_first( av.pos_bub(), 1 ) ) {
        if( reachable( av.pos_bub(), p ) ) {
            tiles.insert( p );
        }
    }
    for( const wrapped_vehicle &wv : here.get_vehicles() ) {
        if( wv.v != nullptr && wv.v->owner == your_fac ) {
            for( const tripoint_abs_ms &veh_pt : wv.v->get_points() ) {
                tiles.insert( here.get_bub( veh_pt ) );
            }
        }
    }
    if( trader_side ) {
        if( who.is_shopkeeper() ) {
            add_fallback_zone( who );
            zone_manager &zmgr = zone_manager::get_manager();
            for( const tripoint_bub_ms &p : zmgr.get_point_set_loot(
                     who.pos_abs(), PICKUP_RANGE, who.get_fac_id() ) ) {
                tiles.insert( p );
            }
        } else if( !who.is_player_ally() ) {
            for( const tripoint_bub_ms &p : closest_points_first( who.pos_bub(), 1 ) ) {
                if( reachable( who.pos_bub(), p ) ) {
                    tiles.insert( p );
                }
            }
        }
    }
    for( const tripoint_bub_ms &p : tiles ) {
        for( item &it : here.i_at( p ) ) {
            item_location found = mp_find_trade_uid_recursive(
                                      item_location( map_cursor( here.get_abs( p ) ), &it ),
                                      uid );
            if( found ) {
                return found;
            }
        }
        const optional_vpart_position vp = here.veh_at( p );
        if( vp ) {
            const std::optional<vpart_reference> cargo = vp.cargo();
            if( cargo ) {
                vehicle &veh = cargo->vehicle();
                vehicle_cursor cursor( veh, cargo->part_index() );
                vehicle_stack stack = cargo->items();
                for( item &it : stack ) {
                    item_location found = mp_find_trade_uid_recursive(
                                              item_location( cursor, &it ), uid );
                    if( found ) {
                        return found;
                    }
                }
            }
        }
    }
    return item_location();
}

static std::map<int, std::pair<character_id, int>> av_trade_pending;

bool host_send_native_trade( int sid, npc &who, int cost )
{
    npc *av = av_session_npc( sid );
    if( av == nullptr ) {
        return false;
    }
    mp_tag_character_items( *av );
    mp_tag_character_items( who );
    const std::vector<mp_remote_trade_row> remote =
        mp_collect_trade_remote( *av, who );
    std::ostringstream os;
    JsonOut js( os );
    js.start_object();
    js.member( "dx", who.pos_bub().x() - av->pos_bub().x() );
    js.member( "dy", who.pos_bub().y() - av->pos_bub().y() );
    js.member( "cost", cost );
    js.member( "npc" );
    who.serialize( js );
    js.member( "remote" );
    js.start_array();
    for( const mp_remote_trade_row &row : remote ) {
        std::ostringstream item_os;
        JsonOut item_js( item_os );
        row.loc->serialize( item_js );
        js.start_object();
        js.member( "side", row.trader_side ? 0 : 1 );
        js.member( "uid", row.uid );
        js.member( "price", row.unit_price );
        js.member( "json", item_os.str() );
        js.end_object();
    }
    js.end_array();
    js.end_object();
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "trade remote sid=%d items=%d\n",
                      sid, static_cast<int>( remote.size() ) );
        std::fclose( f );
    }
    // DDA MP v4.0a-357: trade_ui previews `owed - cost`; the commit must use
    // the same opening balance, not just the service cost. The client's
    // mirrored owed value is never trusted.
    av_trade_pending[sid] = { who.getID(), who.op_of_u.owed - cost };
    return host_send_event_to_sid( sid, os.str(), EVENT_TRADE_NPC );
}



static void mp_diag_mark( const char *what, int sid )
{
    if( !netplay::mp_diag_enabled() ) {
        return;
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "mark %s sid=%d\n", what, sid );
        std::fclose( f );
    }
}

/* DDA MP v4.0a-243: stream the seen overmap around the session avatar. The
 * stock map screen and any overmap-based sidebar widget then show the host's
 * roads, buildings, vehicles and notes instead of the client's empty overmap.
 * Only seen tiles are listed; the block is resent when the avatar crosses an
 * overmap tile or every 20 turns. */
static void mp_send_overmap_block( int sid, npc &av )
{
    static std::map<int, std::pair<tripoint_abs_omt, int>> mp_last_sent;
    constexpr int R = 60;
    const tripoint_abs_omt center = av.pos_abs_omt();
    const int turn = to_turn<int>( calendar::turn );
    auto &last = mp_last_sent[sid];
    if( last.first == center && turn - last.second < 20 ) {
        return;
    }
    last = { center, turn };

    overmap_block ob;
    // Keep the block inside the avatar's own overmap: generating a neighbour
    // on the client is a multi-second freeze, and the host only has to show
    // unseen beyond the border anyway.
    const int om_x0 = ( center.x() / OMAPX ) * OMAPX;
    const int om_y0 = ( center.y() / OMAPY ) * OMAPY;
    const int x0 = std::max( center.x() - R, om_x0 );
    const int x1 = std::min( center.x() + R, om_x0 + OMAPX - 1 );
    const int y0 = std::max( center.y() - R, om_y0 );
    const int y1 = std::min( center.y() + R, om_y0 + OMAPY - 1 );
    ob.width = x1 - x0 + 1;
    ob.height = y1 - y0 + 1;
    ob.origin_x = x0;
    ob.origin_y = y0;
    ob.origin_z = center.z();
    std::map<std::string, uint16_t> ter_index;
    for( int dy = 0; dy < ob.height; dy++ ) {
        for( int dx = 0; dx < ob.width; dx++ ) {
            const tripoint_abs_omt p( ob.origin_x + dx, ob.origin_y + dy, ob.origin_z );
            const om_vision_level vis = overmap_buffer.seen( p );
            if( vis == om_vision_level::unseen ) {
                continue;
            }
            const std::string ter = overmap_buffer.ter( p ).id().str();
            auto ins = ter_index.emplace( ter, static_cast<uint16_t>( ter_index.size() ) );
            if( ins.second ) {
                ob.ter_table.push_back( ter );
            }
            overmap_block::cell c;
            c.index = static_cast<uint16_t>( dy * ob.width + dx );
            c.ter = ins.first->second;
            c.vision = static_cast<uint8_t>( vis );
            c.vehicle = overmap_buffer.has_vehicle( p ) ? 1 : 0;
            ob.cells.push_back( c );
            if( overmap_buffer.has_note( p ) ) {
                ob.notes.push_back( overmap_block::note{
                    c.index, overmap_buffer.note( p ) } );
            }
        }
    }
    netplay::host_send_overmap_to_sid( sid, ob );
    if( netplay::mp_diag_enabled() ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "overmap block sid=%d center=%d,%d seen=%d ter=%d notes=%d\n",
                          sid, center.x(), center.y(),
                          static_cast<int>( ob.cells.size() ),
                          static_cast<int>( ob.ter_table.size() ),
                          static_cast<int>( ob.notes.size() ) );
            std::fclose( f );
        }
    }
}

static void av_send_status( int sid )
{
    mp_quiet_remote_data quiet;
    mp_diag_mark( "status-begin", sid );
    const auto sid_it = av_sid_to_npc.find( sid );
    shared_ptr_fast<npc> npc_ptr;
    if( sid_it != av_sid_to_npc.end() ) {
        npc_ptr = av_find_npc( sid_it->second );
    }
    npc *av = nullptr;
    if( npc_ptr && av_npc_alive( npc_ptr ) ) {
        av = npc_ptr.get();
    } else if( sid_it != av_sid_to_npc.end() ) {
        // In-bubble avatar: the tracker owns it while the overmap buffer has
        // no entry (kept alive for the duration by the tracker).
        npc *raw = g->critter_by_id<npc>( character_id( sid_it->second ) );
        if( raw != nullptr && !raw->is_dead() ) {
            av = raw;
        }
    }
    if( av == nullptr || av->is_dead() ) {
        return;
    }
    mp_diag_mark( "status-pre-scope", sid );
    // DDA MP v4.0a-142: every payload below reads the map around the avatar
    // (sidebar widgets, compass, minimap, aim targets), so run them in the
    // avatar's region. Split regions have their own persistent map; the host
    // region still needs the anchor/hand-back below.
    region_scope scope( sid );
    mp_diag_mark( "status-scope", sid );
    // DDA MP v4.0a-80: every payload below reads the map around the avatar
    // (sidebar widgets, compass, minimap, aim targets). Between the avatar's
    // own steps the bubble lives with the host player, so anchor it here,
    // keeping the shared pointer alive across the anchor, and hand it back.
    const bool mp_re_anchor = !get_map().inbounds( get_map().get_bub( av->pos_abs() ) );
    mp_diag_mark( "status-anchor-check", sid );
    if( scope.split() ) {
        // DDA MP v4.0a-230: every split session has its own bubble. Centre
        // that bubble on its own avatar (mp_anchor_map_on uses a 60-tile band
        // for region maps), so the 121x121 minimap block, which is built from
        // this same bubble, always fits inside it. The host's map is untouched.
        g->mp_anchor_map_on( *av, true );
    } else if( mp_re_anchor ) {
        g->mp_anchor_map_on( *av, true );
    }
    mp_diag_mark( "status-enter", sid );
    netplay::host_send_sheet_to_sid( sid, build_character_sheet( *av ) );
    mp_diag_mark( "status-sheet", sid );
    // DDA MP v4.0a-147: the client's native sidebar must use the host's panel
    // layout, otherwise its log/minimap start at a different row and the
    // panel sets differ. Serialize once and resend on status; the client
    // applies it only when the string changes.
    {
        static std::string mp_panel_layout_json;
        if( mp_panel_layout_json.empty() ) {
            std::ostringstream os;
            JsonOut js( os );
            panel_manager::get_manager().serialize( js );
            mp_panel_layout_json = os.str();
        }
        const bool sent = netplay::host_send_panel_layout_to_sid( sid, mp_panel_layout_json );        static bool mp_panel_sent_logged = false;
        if( sent && !mp_panel_sent_logged && netplay::mp_diag_enabled() ) {
            mp_panel_sent_logged = true;
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "panels: host sent len=%d sid=%d\n",
                              static_cast<int>( mp_panel_layout_json.size() ), sid );
                std::fclose( f );
            }
        }
    }
    // DDA MP v4.1: tag the avatar's items before the raw snapshot so the
    // client's mirror and the row listing carry the same stable ids.
    mp_tag_avatar_items( *av );
    mp_diag_mark( "status-tag", sid );
    // DDA MP v4.0a-27: the raw NPC saves the client's own @ menu; the client
    // deserializes it into a temp NPC and opens Character::disp_info().
    {
        static const bool mp_send_info = []() {
            const char *env = std::getenv( "DDA_MP_NO_INFO_JSON" );
            return env == nullptr || env[0] == '\0' || std::string( env ) == "0";
        }();
        // Serializing the whole NPC is comparatively expensive, but the client
        // runs its menus on this mirror, so every status push carries a fresh
        // raw snapshot (v4.1).
        if( mp_send_info ) {
            std::ostringstream os;
            JsonOut js( os );
            av->serialize( js );
            const std::string char_json = os.str();
            if( std::getenv( "DDA_MP_TEST_TOOL_ATTACH" ) != nullptr &&
                char_json.find( "mp_test_tool" ) != std::string::npos ) {
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f, "status char json sid=%d bytes=%d has_tool=1\n",
                                  sid, static_cast<int>( char_json.size() ) );
                    std::fclose( f );
                }
            }
            netplay::host_send_character_json_to_sid( sid, char_json );
        }
    }
    mp_diag_mark( "status-info", sid );
#if defined(TILES)
    mp_diag_mark( "status-minimap-start", sid );
    {
        // DDA MP v4.0a-12: the host's pixel minimap colours MAP tiles (terrain,
        // furniture, vehicles) around the player, not overmap tiles. Send the
        // same data: a square of map tiles around the avatar.
        minimap_frame mm;
        constexpr int MP_R = 60; // 121x121 map tiles, like the host's pixel minimap
        constexpr int MP_W = MP_R * 2 + 1;
        constexpr int MP_H = MP_R * 2 + 1;
        mm.width = MP_W;
        mm.height = MP_H;
        // The player is always in the middle of the block. The host's pixel
        // minimap is centred on the player too; cells the loaded bubble does
        // not cover stay undrawn (see the inbounds check below).
        mm.center_x = MP_R;
        mm.center_y = MP_R;
        map &here = get_map();
        const tripoint_bub_ms center = av->pos_bub();
        // The shared visibility cache can still belong to the host or to the
        // previous frame's viewer; the map may also have just shifted. Recast
        // it for this avatar, so "seen" means what this client sees right now.
        here.build_map_cache_for( center.z(), false, *av );
        here.invalidate_visibility_cache();
        here.update_visibility_cache( center.z(), av );
        mm.color.reserve( static_cast<size_t>( mm.width ) * mm.height );
        mm.seen.reserve( static_cast<size_t>( mm.width ) * mm.height );
        for( int dy = 0; dy < MP_H; dy++ ) {
            for( int dx = 0; dx < MP_W; dx++ ) {
                const tripoint_bub_ms p = center + tripoint_rel_ms( dx - MP_R, dy - MP_R, 0 );
                nc_color col = c_black;
                // Exactly the host's rule: draw only what is visible now.
                // 0 = not visible (not drawn), 1 = low light (dimmed), 2 = lit.
                uint8_t light = 0;
                if( here.inbounds( p ) ) {
                    const lit_level ll = here.get_cache_ref( center.z() ).visibility_cache[p.x()][p.y()];
                    if( ll != lit_level::BLANK && ll != lit_level::DARK ) {
                        light = ll == lit_level::LOW ? 1 : 2;
                    }
                    if( const optional_vpart_position vp = here.veh_at( p ) ) {
                        col = vp->vehicle().get_display_of_tile( vp->mount_pos() ).color;
                    } else if( const furn_id &furn = here.furn( p ) ) {
                        col = furn->color();
                    } else {
                        col = here.ter( p )->color();
                    }
                }
                mm.color.push_back( static_cast<uint32_t>( mp_base_color_index( col ) ) );
                mm.seen.push_back( light );
            }
        }
        // Critter beacons (same idea as the host's pixel minimap diamonds).
        for( monster &mon : g->all_monsters() ) {
            if( !av->sees( here, mon.pos_bub() ) ) {
                continue;
            }
            const tripoint_bub_ms mp = mon.pos_bub();
            const int bx = mp.x() - center.x();
            const int by = mp.y() - center.y();
            if( std::abs( bx ) <= MP_R && std::abs( by ) <= MP_R ) {
                const monster_attitude matt = mon.attitude( av );
                const bool hostile = matt == MATT_ATTACK || matt == MATT_FOLLOW;
                minimap_frame::beacon be;
                be.dx = bx;
                be.dy = by;
                be.color = static_cast<uint32_t>( hostile ? 1 :
                                                mp_base_color_index( mon.symbol_color() ) );
                be.name = mon.get_name();
                be.sym = mon.symbol();
                be.is_character = 0;
                be.attitude = static_cast<int32_t>( mon.attitude_to( *av ) );
                be.sees_you = mon.sees( here, *av ) ? 1 : 0;
                be.hp_pct = mon.get_hp_max() > 0 ? 100 * mon.get_hp() / mon.get_hp_max() : 0;
                be.name_color = static_cast<uint8_t>( mp_base_color_index( mon.symbol_color() ) );
                mm.beacons.push_back( std::move( be ) );
            }
        }
        for( npc &guy : g->all_npcs() ) {
            if( &guy == av || !av->sees( here, guy.pos_bub() ) ) {
                continue;
            }
            const tripoint_bub_ms mp = guy.pos_bub();
            const int bx = mp.x() - center.x();
            const int by = mp.y() - center.y();
            if( std::abs( bx ) <= MP_R && std::abs( by ) <= MP_R ) {
                minimap_frame::beacon be;
                be.dx = bx;
                be.dy = by;
                be.color = static_cast<uint32_t>( mp_base_color_index( guy.symbol_color() ) );
                be.name = guy.get_name();
                be.sym = "@";
                be.is_character = 1;
                be.attitude = static_cast<int32_t>( guy.attitude_to( *av ) );
                be.npc_attitude = static_cast<int32_t>( guy.get_attitude() );
                be.sees_you = guy.sees( here, *av ) ? 1 : 0;
                be.hp_pct = guy.get_hp_max() > 0 ? 100 * guy.get_hp() / guy.get_hp_max() : 0;
                be.name_color = static_cast<uint8_t>( mp_base_color_index( guy.symbol_color() ) );
                if( guy.is_armed() ) {
                    be.wielded = guy.get_wielded_item()->tname();
                }
                mm.beacons.push_back( std::move( be ) );
            }
        }
        // The host player is an avatar, not an NPC вЂ” add it explicitly.
        {
            avatar &host_u = get_avatar();
            if( av->sees( here, host_u.pos_bub() ) ) {
                const tripoint_bub_ms mp = host_u.pos_bub();
                const int bx = mp.x() - center.x();
                const int by = mp.y() - center.y();
                if( std::abs( bx ) <= MP_R && std::abs( by ) <= MP_R ) {
                    minimap_frame::beacon be;
                    be.dx = bx;
                    be.dy = by;
                    be.color = static_cast<uint32_t>(
                                   mp_base_color_index( host_u.symbol_color() ) );
                    be.name = host_u.get_name();
                    be.sym = "@";
                    be.is_character = 1;
                    be.attitude = static_cast<int32_t>( host_u.attitude_to( *av ) );
                    be.npc_attitude = 0;
                    be.sees_you = 1;
                    be.hp_pct = host_u.get_hp_max() > 0 ?
                                100 * host_u.get_hp() / host_u.get_hp_max() : 0;
                    be.name_color = static_cast<uint8_t>(
                                        mp_base_color_index( host_u.symbol_color() ) );
                    if( host_u.is_armed() ) {
                        be.wielded = host_u.get_wielded_item()->tname();
                    }
                    mm.beacons.push_back( std::move( be ) );
                }
            }
        }
        // DDA MP: local-frame creature facts for the client aim panel.
        {
            std::vector<netplay::aim_target> targets;
            const tripoint_bub_ms ac = av->pos_bub();
            auto add_target = [&]( const Creature & cr, bool is_character ) {
                if( !av->sees( here, cr.pos_bub() ) ) {
                    return;
                }
                const tripoint_bub_ms cp = cr.pos_bub();
                const int dx = cp.x() - ac.x();
                const int dy = cp.y() - ac.y();
                if( std::abs( dx ) > 60 || std::abs( dy ) > 60 ) {
                    return;
                }
                netplay::aim_target t;
                t.dx = dx;
                t.dy = dy;
                t.is_character = is_character ? 1 : 0;
                t.attitude = static_cast<int32_t>( cr.attitude_to( *av ) );
                t.npc_attitude = 0;
                t.sees_you = cr.sees( here, *av ) ? 1 : 0;
                t.hp_pct = cr.get_hp_max() > 0 ? 100 * cr.get_hp() / cr.get_hp_max() : 0;
                t.dodge = static_cast<int32_t>( cr.get_dodge() );
                t.name_color = static_cast<uint8_t>(
                                   mp_base_color_index( cr.symbol_color() ) );
                t.name = cr.get_name();
                if( const npc *n = dynamic_cast<const npc *>( &cr ); n != nullptr ) {
                    t.is_character = 1;
                    t.npc_attitude = static_cast<int32_t>( n->get_attitude() );
                    if( n->is_armed() ) {
                        t.wielded = n->get_wielded_item()->tname();
                    }
                }
                targets.push_back( std::move( t ) );
            };
            for( monster &mon : g->all_monsters() ) {
                add_target( mon, false );
            }
            for( npc &guy : g->all_npcs() ) {
                if( &guy != av ) {
                    add_target( guy, true );
                }
            }
            {
                avatar &host_u = get_avatar();
                if( host_u.pos_bub() != ac && av->sees( here, host_u.pos_bub() ) ) {
                    netplay::aim_target t;
                    t.dx = host_u.pos_bub().x() - ac.x();
                    t.dy = host_u.pos_bub().y() - ac.y();
                    t.is_character = 1;
                    t.attitude = static_cast<int32_t>( host_u.attitude_to( *av ) );
                    t.sees_you = 1;
                    t.hp_pct = host_u.get_hp_max() > 0 ?
                               100 * host_u.get_hp() / host_u.get_hp_max() : 0;
                    t.name_color = static_cast<uint8_t>(
                                       mp_base_color_index( host_u.symbol_color() ) );
                    t.name = host_u.get_name();
                    if( host_u.is_armed() ) {
                        t.wielded = host_u.get_wielded_item()->tname();
                    }
                    targets.push_back( std::move( t ) );
                }
            }
            netplay::host_send_aim_targets_to_sid( sid, targets );
        }
        netplay::host_send_minimap_to_sid( sid, mm );
        // The recast above left the shared visibility cache holding THIS
        // session's FOV. The host's own pixel minimap reads that cache when
        // only its panel is invalidated (no terrain redraw), so it would show
        // the client's view. Put the host player's cast back.
        if( !scope.split() ) {
            here.invalidate_visibility_cache();
            here.build_map_cache_for( center.z(), false, get_avatar() );
            here.update_visibility_cache( center.z() );
        }
    }
    mp_diag_mark( "status-minimap-done", sid );
#endif
    // DDA MP v4.0a-243: seen-overmap block for the stock map screen and any
    // overmap-based sidebar widget.
    mp_send_overmap_block( sid, *av );
    mp_diag_mark( "status-end", sid );
    // DDA MP v4.1: no row listing is streamed any more. The client's mirror
    // names items by mp_uid, so inventory/throw/pocket intents address the
    // same host item without a synchronized row table.
    // DDA MP v4.0a-115: the rendered sidebar is not streamed either; the
    // client draws the same panels from its character mirror, so only raw
    // state crosses the wire.
    if( mp_re_anchor && !scope.split() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
}

/* DDA MP v4.1: resolve a stable item id on a character (session avatar or a
 * trade partner). The id rides in the item's own variables, so it survives
 * snapshots and container moves. */
static item_location mp_find_character_uid( Character &who, const std::string &uid )
{
    item_location found;
    std::function<void( item_location )> walk = [&]( item_location loc ) {
        if( found || !loc ) {
            return;
        }
        if( loc->get_var( "mp_uid", std::string() ) == uid ||
            std::to_string( loc->uid().get_value() ) == uid ) {
            found = loc;
            return;
        }
        for( item *child : loc->get_contents().all_items_top() ) {
            if( child != nullptr ) {
                walk( item_location( loc, child ) );
            }
        }
    };
    for( item *it : who.inv_dump() ) {
        if( it == nullptr || found ) {
            continue;
        }
        walk( who.is_wielding( *it ) ? who.get_wielded_item() : item_location( who, it ) );
    }
    return found;
}

static item_location av_find_by_uid( npc &av, const std::string &uid )
{
    return mp_find_character_uid( av, uid );
}

namespace {
/* Scope the host "player" to one session avatar while a vehicle menu entry is
 * built or executed, an activity runs, or an item/examine action is applied.
 * get_player_character() is used by most callbacks; get_avatar() deliberately
 * stays the host avatar. */
struct mp_player_character_scope {
    Character *previous = nullptr;
    explicit mp_player_character_scope( Character &who )
        : previous( get_player_character_override() ) {
        set_player_character_override( &who );
    }
    ~mp_player_character_scope() {
        set_player_character_override( previous );
    }
    mp_player_character_scope( const mp_player_character_scope & ) = delete;
    mp_player_character_scope &operator=( const mp_player_character_scope & ) = delete;
};
} // namespace

void host_pump_inventory_actions()
{
    if( !host_is_running() ) {
        return;
    }
    host_region_sync();
    // DDA MP v4.0a-80: map-bound work below anchors the bubble on the session
    // avatar; hand it back to the host player when the pump is done.
    bool mp_anchored = false;
    for( int budget = 0; budget < 8; budget++ ) {
        int sid = 0;
        int node = 0;
        int action = 0;
        int generation = 0;
        std::vector<int> targets;
        netplay::inventory_uid_action ua;
        const bool have_uid = netplay::host_pop_inventory_uid( ua );
        if( have_uid ) {
            sid = ua.sid;
            action = ua.action;
        } else if( !netplay::host_pop_inventory_action( sid, node, action, generation, targets ) ) {
            break;
        }
        if( !have_uid && generation != av_inv_gen[sid] ) {
            // The row list the client acted on is stale; applying the index
            // could hit a different item.
            netplay::host_send_event_to_sid(
                sid, netplay::fork_text( "The inventory changed. Reopen it and try again." ),
                static_cast<int>( m_info ) );
            continue;
        }
        shared_ptr_fast<npc> npc_ptr;
        {
            const auto sid_it = av_sid_to_npc.find( sid );
            if( sid_it != av_sid_to_npc.end() ) {
                npc_ptr = av_find_npc( sid_it->second );
            }
        }
        if( !npc_ptr || !av_npc_alive( npc_ptr ) ) {
            continue;
        }
        npc *av = npc_ptr.get();
        // DDA MP v4.0a-142: the whole action runs in the avatar's region.
        region_scope scope( sid );
        // Item actions and activity selectors must resolve to the client.
        mp_player_character_scope player_scope( *av );
        // DDA MP v4.0a-357: item actions such as unload with multiple
        // gunmods can open a uilist/query; route it to the owning client,
        // never to the host's screen.
        mp_prompt_scope prompt_scope( sid );
        // Map-bound actions (drop, spill checks) must see the avatar's own
        // reality bubble, exactly like a movement key does. Keep the shared
        // pointer alive: anchoring can unload/reload tracker entries.
        g->mp_anchor_map_on( *av, true );
        mp_anchored = true;
        const auto it = av_inv_nodes.find( sid );
        item_location loc;
        std::vector<item_location> target_locs;
        if( have_uid ) {
            loc = av_find_by_uid( *av, ua.uids.empty() ? std::string() : ua.uids.front() );
            targets = ua.ints;
            for( std::size_t k = 1; k < ua.uids.size(); k++ ) {
                item_location src = av_find_by_uid( *av, ua.uids[k] );
                if( src ) {
                    target_locs.push_back( src );
                }
            }
            if( !loc ) {
                netplay::host_send_event_to_sid(
                    sid, netplay::fork_text( "That item moved. Reopen the inventory and try again." ),
                    static_cast<int>( m_info ) );
                continue;
            }
            if( action == 'v' && !ua.json.empty() ) {
                try {
                    JsonValue jv = json_loader::from_string( ua.json );
                    std::vector<JsonObject> settings;
                    for( const JsonValue &entry : jv.get_array() ) {
                        settings.push_back( entry.get_object() );
                    }
                    std::size_t idx = 0;
                    for( item_pocket *pocket : loc->get_pockets( []( const item_pocket & ) {
                    return true;
                    } ) ) {
                        if( idx < settings.size() ) {
                            pocket->settings.deserialize( settings[idx] );
                        }
                        ++idx;
                    }
                    av_send_status( sid );
                } catch( const std::exception &e ) {
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                        std::fprintf( f, "pocket settings error sid=%d: %s\n", sid, e.what() );
                        std::fclose( f );
                    }
                }
                continue;
            }
        } else {
            if( it == av_inv_nodes.end() || node < 0 ||
                node >= static_cast<int>( it->second.size() ) ) {
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f, "sid=%d node=%d key=%c result=invalid-node\n",
                                  sid, node, static_cast<char>( action ) );
                    std::fclose( f );
                }
                continue;
            }
            loc = it->second[node];
        }
        if( !loc ) {
            continue;
        }
        const std::string item_id = loc->typeId().str();
        auto deny = [&]( const std::string & msg ) {
            if( !msg.empty() ) {
                netplay::host_send_event_to_sid( sid, msg, static_cast<int>( m_bad ) );
            }
        };
        bool changed = false;
        switch( action ) {
            case 'w': { // wield
                const ret_val<void> can = av->can_wield( *loc );
                if( !can.success() ) {
                    deny( can.str() );
                    break;
                }
                changed = av->wield( loc );
                if( netplay::mp_diag_enabled() ) {
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f, "wield cmd sid=%d item=%s changed=%d armed=%d\n",
                                      sid, item_id.c_str(), changed ? 1 : 0,
                                      av->is_armed() ? 1 : 0 );
                        std::fclose( f );
                    }
                }
                break;
            }
            case 'W': { // wear
                const ret_val<void> can = av->can_wear( *loc );
                if( !can.success() ) {
                    deny( can.str() );
                    break;
                }
                changed = av->wear( loc, false ).has_value();
                break;
            }
            case 'T': { // take off
                const ret_val<void> can = av->can_takeoff( *loc );
                if( !can.success() ) {
                    deny( can.str() );
                    break;
                }
                changed = av->takeoff( loc );
                break;
            }
            case 'd': { // drop
                const ret_val<void> can = av->can_drop( *loc );
                if( !can.success() ) {
                    deny( can.str() );
                    break;
                }
                av->Character::drop( loc, av->pos_bub() );
                changed = true;
                break;
            }
            case 'F': { // directional drop: ints are dx, dy
                const int dx = ua.ints.size() > 0 ? ua.ints[0] : 0;
                const int dy = ua.ints.size() > 1 ? ua.ints[1] : 0;
                if( std::abs( dx ) > 1 || std::abs( dy ) > 1 || ( dx == 0 && dy == 0 ) ) {
                    deny( netplay::fork_text( "You can't drop there." ) );
                    break;
                }
                const ret_val<void> can = av->can_drop( *loc );
                if( !can.success() ) {
                    deny( can.str() );
                    break;
                }
                const tripoint_bub_ms target =
                    av->pos_bub() + tripoint_rel_ms( dx, dy, 0 );
                av->Character::drop( loc, target );
                changed = true;
                break;
            }
            case 'g': { // give to an adjacent player (partner interaction)
                Character *target = nullptr;
                int target_sid = -1;
                int best = 3;
                for( const auto &entry : av_sid_to_npc ) {
                    if( entry.first == sid ) {
                        continue;
                    }
                    npc *other = host_session_avatar_npc( entry.first );
                    if( other == nullptr || other == av || other->is_dead() ) {
                        continue;
                    }
                    const int d = rl_dist( av->pos_abs(), other->pos_abs() );
                    if( d <= 2 && d < best ) {
                        best = d;
                        target = other;
                        target_sid = entry.first;
                    }
                }
                avatar &host_player = get_avatar();
                if( static_cast<Character *>( &host_player ) != av ) {
                    const int d = rl_dist( av->pos_abs(), host_player.pos_abs() );
                    if( d <= 2 && d < best ) {
                        best = d;
                        target = &host_player;
                        target_sid = 0;
                    }
                }
                if( target == nullptr ) {
                    deny( netplay::fork_text( "There is no one close enough to give it to." ) );
                    break;
                }
                const std::string gift_name = loc->tname();
                const std::string gift_arg = mp_item_arg( *loc );
                item gift = *loc;
                loc.remove_item();
                target->i_add_or_drop( gift );
                netplay::host_send_event_fmt_to_sid(
                    sid, "You give %1$s a %2$s.",
                    { target->get_name(), gift_arg },
                    static_cast<int>( m_good ) );
                if( target_sid > 0 ) {
                    netplay::host_send_event_fmt_to_sid(
                        target_sid, "%1$s gives you a %2$s.",
                        { av->get_name(), gift_arg },
                        static_cast<int>( m_good ) );
                    av_send_status( target_sid );
                } else {
                    add_msg( m_good, netplay::fork_text( "%s gives you the %s." ), av->get_name(), gift_name );
                }
                changed = true;
                break;
            }
            case 'E': { // eat / drink
                const ret_val<edible_rating> can = av->can_eat( *loc );
                if( !can.success() &&
                    ( can.value() == INEDIBLE || can.value() == INEDIBLE_MUTATION ) ) {
                    deny( can.str() );
                    break;
                }
                changed = av->consume( loc ) != trinary::NONE;
                break;
            }
            case 'f':   // favorite
                loc->is_favorite = !loc->is_favorite;
                changed = true;
                break;
            case 'c':   // change side (worn layer / gun mode)
                changed = av->change_side( loc );
                break;
            case 'U':   // unload
                changed = av->unload( loc );
                break;
            case 'D': { // disassemble the chosen item (silent: no host dialogs)
                if( netplay::mp_diag_enabled() ) {
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f, "disassemble: pos=%d,%d z=%d fine=%.2f ambient=%.2f\n",
                                      av->pos_bub().x(), av->pos_bub().y(), av->pos_bub().z(),
                                      av->fine_detail_vision_mod(),
                                      get_map().ambient_light_at( av->pos_bub() ) );
                        std::fclose( f );
                    }
                }
                if( av->disassemble( loc, false, false, true ) ) {
                    changed = true;
                }
                break;
            }
            case 'm':   // mend
                av->mend_item( item_location( loc ), false );
                changed = true;
                break;
            case 'a':   // activate / use
                changed = av->invoke_item( loc.get_item(), av->pos_bub(), -1 );
                break;
            case 'r': { // reload
                item::reload_option opt = av->select_ammo( loc, false );
                if( !opt ) {
                    deny( netplay::fork_text( "You have no compatible ammo for that." ) );
                    break;
                }
                av->assign_activity( reload_activity_actor( std::move( opt ) ) );
                changed = true;
                break;
            }
            case 'p': { // part reload (do not consider empty magazines)
                item::reload_option opt = av->select_ammo( loc, false, false );
                if( !opt ) {
                    deny( netplay::fork_text( "You have no compatible ammo for that." ) );
                    break;
                }
                av->assign_activity( reload_activity_actor( std::move( opt ) ) );
                changed = true;
                break;
            }
            case '=':   // reassign inventory letter
                if( !targets.empty() ) {
                    const int ch = targets.front();
                    loc->invlet = ch == ' ' ? 0 : ch;
                    changed = true;
                }
                break;
            case '>':   // hide contents
                for( item_pocket *pocket : loc->get_standard_pockets() ) {
                    pocket->settings.set_collapse( true );
                }
                changed = true;
                break;
            case '<':   // show contents
                for( item_pocket *pocket : loc->get_standard_pockets() ) {
                    pocket->settings.set_collapse( false );
                }
                changed = true;
                break;
            case 'o':   // open container: the client lists nested rows
                for( item_pocket *pocket : loc->get_standard_pockets() ) {
                    pocket->settings.set_collapse( false );
                }
                changed = true;
                break;
            case 'R': { // read
                std::vector<std::string> fail_messages;
                const Character *reader = av->get_book_reader( *loc, fail_messages );
                if( reader == nullptr ) {
                    for( const std::string &reason : fail_messages ) {
                        deny( reason );
                    }
                    if( fail_messages.empty() ) {
                        deny( netplay::fork_text( "You can't read that." ) );
                    }
                    break;
                }
                item_location ereader;
                av->assign_activity( read_activity_actor(
                                         av->time_to_read( *loc, *reader ), loc, ereader, false ) );
                changed = true;
                break;
            }
            case 't': { // throw at a tile offset chosen on the client
                if( targets.size() < 2 ) {
                    deny( netplay::fork_text( "Invalid target." ) );
                    break;
                }
                if( av->is_worn( *loc ) ) {
                    const ret_val<void> can = av->can_takeoff( *loc );
                    if( !can.success() ) {
                        deny( can.str() );
                        break;
                    }
                }
                if( !av->is_wielding( *loc ) && !av->wield( loc ) ) {
                    deny( netplay::fork_text( "You can't wield that." ) );
                    break;
                }
                item_location weapon = av->get_wielded_item();
                if( !weapon ) {
                    deny( _( "You aren't holding something you can throw." ) );
                    break;
                }
                const tripoint_bub_ms from = av->pos_bub();
                const tripoint_bub_ms target( from.x() + targets[0],
                                              from.y() + targets[1], from.z() );
                if( !get_map().inbounds( target ) ) {
                    deny( netplay::fork_text( "You can't throw there." ) );
                    break;
                }
                item thrown = *weapon;
                if( thrown.count_by_charges() && thrown.charges > 1 ) {
                    thrown.charges = 1;
                    weapon->mod_charges( -1 );
                } else {
                    av->remove_weapon();
                }
                av->throw_item( target, thrown );
                changed = true;
                break;
            }
            case 'i': { // insert source item(s) into this container
                if( loc->will_spill_if_unsealed() && !av->is_wielding( *loc ) ) {
                    deny( string_format(
                              _( "The %s would spill unless it's on the ground or wielded." ),
                              loc->type_name() ) );
                    break;
                }
                if( !target_locs.empty() ) {
                    for( item_location src : target_locs ) {
                        if( !src || src == loc ) {
                            continue;
                        }
                        const item copy = *src.get_item();
                        const ret_val<void> put = loc->put_in( copy, pocket_type::CONTAINER );
                        if( !put.success() ) {
                            deny( put.str() );
                            continue;
                        }
                        src.remove_item();
                        changed = true;
                    }
                    break;
                }
                for( const int target : targets ) {
                    if( target < 0 || target >= static_cast<int>( it->second.size() ) ) {
                        continue;
                    }
                    item_location src = it->second[target];
                    if( !src || src == loc ) {
                        continue;
                    }
                    const item copy = *src.get_item();
                    const ret_val<void> put = loc->put_in( copy, pocket_type::CONTAINER );
                    if( !put.success() ) {
                        deny( put.str() );
                        continue;
                    }
                    src.remove_item();
                    changed = true;
                }
                break;
            }
            default:
                // Actions not wired to the host yet: tell the client instead
                // of silently doing nothing.
                netplay::host_send_event_to_sid(
                    sid, _( "That action is not available to netplay clients yet." ),
                    static_cast<int>( m_info ) );
                break;
        }
        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
            std::fprintf( f, "sid=%d node=%d key=%c item=%s result=%s\n",
                          sid, node, static_cast<char>( action ), item_id.c_str(),
                          changed ? "ok" : "no-change" );
            std::fclose( f );
        }
        if( changed ) {
            // New packet also rebuilds av_inv_nodes for the next action.
            av_send_status( sid );
        }
    }

    // DDA MP v4.0a-31: pocket settings edited on the client.
    for( int budget = 0; budget < 4; budget++ ) {
        int sid = 0;
        int node = 0;
        int generation = 0;
        std::string json;
        if( !netplay::host_pop_inventory_settings( sid, node, generation, json ) ) {
            break;
        }
        if( generation != av_inv_gen[sid] ) {
            netplay::host_send_event_to_sid(
                sid, netplay::fork_text( "The inventory changed. Reopen it and try again." ),
                static_cast<int>( m_info ) );
            continue;
        }
        const auto sid_it = av_sid_to_npc.find( sid );
        if( sid_it == av_sid_to_npc.end() ) {
            continue;
        }
        shared_ptr_fast<npc> npc_ptr = av_find_npc( sid_it->second );
        if( !npc_ptr || !av_npc_alive( npc_ptr ) ) {
            continue;
        }
        g->mp_anchor_map_on( *npc_ptr, true );
        mp_anchored = true;
        const auto nodes_it = av_inv_nodes.find( sid );
        if( nodes_it == av_inv_nodes.end() || node < 0 ||
            node >= static_cast<int>( nodes_it->second.size() ) ) {
            continue;
        }
        item_location loc = nodes_it->second[node];
        if( !loc ) {
            continue;
        }
        try {
            JsonValue jv = json_loader::from_string( json );
            JsonArray ja = jv.get_array();
            std::vector<item_pocket *> pockets = loc->get_pockets(
            []( const item_pocket & ) {
                return true;
            } );
            std::size_t idx = 0;
            while( ja.has_more() && idx < pockets.size() ) {
                JsonObject jo = ja.next_object();
                pockets[idx]->settings.deserialize( jo );
                ++idx;
            }
            av_send_status( sid );
        } catch( ... ) {
            // Malformed payload: ignore rather than break the session.
        }
    }

    // DDA MP v4.0a-43: host-computed aiming panel for the client's cursor.
    for( int budget = 0; budget < 8; budget++ ) {
        int sid = 0;
        int node = 0;
        int generation = 0;
        int dx = 0;
        int dy = 0;
        if( !netplay::host_pop_aim_request( sid, node, generation, dx, dy ) ) {
            break;
        }
        if( generation != av_inv_gen[sid] ) {
            continue;
        }
        const auto sid_it = av_sid_to_npc.find( sid );
        if( sid_it == av_sid_to_npc.end() ) {
            continue;
        }
        shared_ptr_fast<npc> npc_ptr = av_find_npc( sid_it->second );
        if( !npc_ptr || !av_npc_alive( npc_ptr ) ) {
            continue;
        }
        g->mp_anchor_map_on( *npc_ptr, true );
        mp_anchored = true;
        const auto nodes_it = av_inv_nodes.find( sid );
        if( nodes_it == av_inv_nodes.end() || node < 0 ||
            node >= static_cast<int>( nodes_it->second.size() ) ) {
            continue;
        }
        item_location loc = nodes_it->second[node];
        if( !loc ) {
            continue;
        }
        const tripoint_bub_ms target = npc_ptr->pos_bub() +
                                       tripoint_rel_ms( dx, dy, 0 );
        const target_handler::netplay_aim_panel panel = target_handler::netplay_throw_panel(
                    *npc_ptr, *loc.get_item(), target );
        if( panel.width > 0 && panel.height > 0 ) {
            sidebar_frame sb;
            sb.width = panel.width;
            sb.height = panel.height;
            sb.cells.resize( panel.cells.size() );
            for( size_t ci = 0; ci < panel.cells.size(); ci++ ) {
                sb.cells[ci].text = panel.cells[ci].text;
                sb.cells[ci].color = panel.cells[ci].color;
            }
            netplay::host_send_aim_panel_to_sid( sid, sb );
        }
    }
    // Return the bubble to the host player after this pump (see the movement
    // pump: the host must never render from a client's POV).
    if( mp_anchored ) {
        g->mp_anchor_map_on( get_avatar() );
    }
}

/* DDA MP v4.0a-97: stream the ground items of the given tiles for the client's
 * pickup selector. Shared by 'g' (one chosen tile) and 'G'/pickup-all. */
static void mp_send_pickup_listing( int sid, npc &av,
                                    const std::vector<tripoint_bub_ms> &tiles )
{
    map &here = get_map();
    const tripoint_bub_ms pos = av.pos_bub();
    netplay::inv_packet pkt;
    std::vector<av_pick_row> rows;
    for( const tripoint_bub_ms &p : tiles ) {
        if( !here.inbounds( p ) ) {
            continue;
        }
        const auto add_pick_item = [&]( item & it ) {
            netplay::inv_entry_view e;
            e.id = it.typeId().str();
            e.name = netplay::inv_strip_tags( it.display_name( it.count(), false ) );
            e.count = it.count();
            e.charges = it.charges;
            e.weight_g = static_cast<long>( units::to_gram( it.weight() ) );
            e.volume_ml = static_cast<long>( units::to_milliliter( it.volume() ) );
            e.side_mm = static_cast<int>( units::to_millimeter( it.length() ) );
            e.container = it.is_container();
            e.color_index = netplay::inv_color_index( it.color_in_inventory() );
            e.damage = it.damage();
            e.filthy = it.is_filthy();
            // DDA MP v4.0a-307: stable host item id for the pickup action, so
            // two same-type items on one tile stay distinguishable.
            e.uid = std::to_string( it.uid().get_value() );
            // DDA MP v4.0a-257: the exact item state for the client's menu:
            // corpse mtype/pulped flag, variant, contents, dirtiness. The flat
            // fields above cannot reconstruct it.
            {
                std::ostringstream mp_item_os;
                JsonOut mp_item_js( mp_item_os );
                it.serialize( mp_item_js );
                e.item_json = mp_item_os.str();
            }
            const item_category &cat = it.get_category_shallow();
            e.category = cat.name_header();
            e.category_id = cat.get_id().str();
            e.category_rank = cat.sort_rank();
            e.dx = p.x() - pos.x();
            e.dy = p.y() - pos.y();
            // The apply path runs the vanilla pickup, which prompts for
            // unusual cases; offer items that need no prompt. Check one
            // charge, not the whole stack: partial pickup must remain
            // possible even when the full stack is too heavy.
            item stash_check = it;
            if( stash_check.count_by_charges() ) {
                stash_check.charges = 1;
            }
            e.can_take = av.can_stash( stash_check ) &&
                         !it.made_of_from_type( phase_id::LIQUID ) &&
                         !it.made_of_from_type( phase_id::GAS ) &&
                         !it.is_bucket_nonempty() &&
                         !it.is_frozen_liquid() &&
                         it.is_owned_by( av, true );
            pkt.entries.push_back( e );
            rows.push_back( { here.get_abs( p ), it.typeId().str(),
                              it.uid().get_value() } );
        };
        for( item &it : here.i_at( p ) ) {
            add_pick_item( it );
        }
        // DDA MP v4.0a-359: vehicle cargo is part of the same pickup list.
        if( const optional_vpart_position vp = here.veh_at( p ) ) {
            if( const std::optional<vpart_reference> cargo = vp.cargo() ) {
                vehicle_stack stack = cargo->items();
                for( item &it : stack ) {
                    add_pick_item( it );
                }
            }
        }
    }
    if( pkt.entries.empty() ) {
        netplay::host_send_event_to_sid(
            sid, _( "There is nothing to pick up here." ), static_cast<int>( m_info ) );
        return;
    }
    av_pick_nodes[sid] = std::move( rows );
    pkt.header.generation = ++av_pick_gen[sid];
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "pickup list sid=%d pos=%d,%d rows=%d gen=%d\n",
                      sid, pos.x(), pos.y(),
                      static_cast<int>( pkt.entries.size() ), pkt.header.generation );
        for( int i = 0; i < static_cast<int>( pkt.entries.size() ); ++i ) {
            const netplay::inv_entry_view &e = pkt.entries[i];
            std::fprintf( f, "pickup list row %d id=%s dmg=%d uid=%s\n",
                          i, e.id.c_str(), e.damage, e.uid.c_str() );
        }
        std::fclose( f );
    }
    netplay::host_send_pickup_to_sid( sid, netplay::serialize_inv_packet( pkt ) );
}

/* DDA MP v4.0a-72: choices made in the client's own action menu. Each order
 * is applied to the session's avatar NPC on the main thread, so the client can
 * do what the host can. Actions that need map-bound or avatar-only UIs are
 * answered with a message until their own bridge lands. */
/* DDA MP v4.0a-119: relay the messages an engine action just produced to the
 * acting session. The host log keeps them too, so a client's action remains
 * visible on the host screen. */
static void mp_send_pickup_listing( int sid, npc &av,
                                    const std::vector<tripoint_bub_ms> &tiles );

static void mp_forward_new_messages( int sid, std::size_t before_generation )
{
    const std::size_t after_generation = Messages::generation();
    if( after_generation <= before_generation ) {
        return;
    }
    std::size_t count = after_generation - before_generation;
    // The rotating MESSAGE_LIMIT buffer may have dropped some of them; only
    // the newest `size()` entries still exist.
    count = std::min( count, Messages::size() );
    if( count == 0 ) {
        return;
    }
    const std::vector<std::pair<std::string, int>> recent =
        Messages::recent_messages_typed( count );
    for( const auto &m : recent ) {
        netplay::host_send_event_to_sid( sid, m.first, m.second );
        if( netplay::mp_diag_enabled() ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "forward sid=%d msg=%s\n", sid, m.first.c_str() );
                std::fclose( f );
            }
        }
    }
    // DDA MP v4.0a-160: the action ran for the session avatar, not for the
    // host player. Forward the lines and take them back out of the host's
    // log instead of painting another player's events into it.
    Messages::remove_last( count );
}

void host_forward_new_messages( int sid, std::size_t before_generation )
{
    mp_forward_new_messages( sid, before_generation );
}

/* DDA MP v4.0a-378: action handlers have many early exits (invalid rows,
 * nothing to take, stale generation). The guard forwards the engine lines
 * written since construction to the acting session on every exit path and
 * removes them from the host's log, so a shared bubble behaves like a split
 * region. */
struct mp_msg_forward_guard {
    int sid;
    std::size_t before;
    mp_msg_forward_guard( int s, std::size_t b ) : sid( s ), before( b ) {}
    ~mp_msg_forward_guard() {
        mp_forward_new_messages( sid, before );
    }
};

/* DDA MP v4.0a-245: what counts as a smash target. map::bash() also smashes
 * glass items and fields, so a floor tile holding only shards must not be
 * rejected by the terrain-only is_bashable() test. */
static bool mp_has_smash_target( map &here, const tripoint_bub_ms &p )
{
    static const material_id mp_mat_glass( "glass" );
    if( here.is_bashable( p ) || here.veh_at( p ) || here.field_at( p ).field_count() > 0 ) {
        return true;
    }
    for( const item &it : here.i_at( p ) ) {
        if( it.can_revive() || it.made_of( mp_mat_glass ) ) {
            return true;
        }
    }
    return false;
}

/* DDA MP v4.0a-244: one smash at a chosen tile. Shared by the nearest-tile
 * action (old clients) and the "smash" intent that carries a direction. */
static void host_smash_at( int sid, npc &av, const tripoint_bub_ms &target )
{
    map &here = get_map();
    // DDA MP v4.0a-384: one smash order while an activity is already running
    // must not start another one. The client's smash is an intent, so it
    // bypasses the key-pump "any key cancels" rule; a held key therefore
    // stacked a fresh pulp activity on every repeat. The new activity reset
    // the turn processing before a corpse could take damage, pushed the old
    // one into the unlimited backlog, and sent a full session picture each
    // time (the host memory growth). Movement keys still cancel an activity
    // through the normal key path.
    if( !av.activity.is_null() ) {
        av_move_pool[sid] = 0;
        av.set_moves( 0 );
        av_mark_acted( sid );
        av_send_status( sid );
        return;
    }
    // Same priority as avatar::smash(): a revivable corpse is pulped instead of
    // bashing the floor underneath it.
    for( const item &it : here.i_at( target ) ) {
        if( it.can_revive() ) {
            const int corpse_damage = it.damage();
            av.assign_activity( pulp_activity_actor( here.get_abs( target ) ) );
            // Pulping spends the whole turn, like the stock action. Without
            // this the per-session pool stayed full, host_round_done() kept
            // waiting for the client, and the player had to send another
            // order every round (which in turn restarted the pulp).
            av_move_pool[sid] = 0;
            av.set_moves( 0 );
            av_mark_acted( sid );
            netplay::host_send_hover_to_sid( sid, "" );
            av_send_session_picture( sid, av.pos_bub(), &av );
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f,
                              "smash pulp sid=%d at=%d,%d damage=%d activity=%s moves=%d\n",
                              sid, target.x(), target.y(), corpse_damage,
                              av.activity ? av.activity.id().str().c_str() : "-",
                              av.get_moves() );
                std::fclose( f );
            }
            return;
        }
    }
    const std::size_t msg_before = Messages::generation();
    const int move_cost = !av.is_armed() ? 80 :
                          static_cast<int>( av.get_wielded_item()->attack_time( av ) * 0.8 );
    const bash_params br = here.bash( target, av.smash_ability(), false, false, false );
    // DDA MP test hook: a plain global add_msg() inside a client action must be
    // forwarded to that client and removed from the host's log.
    if( const char *test_global = std::getenv( "DDA_MP_TEST_GLOBAL_MSG" );
        test_global != nullptr && test_global[0] != '\0' ) {
        add_msg( "GLOBALCLIENTMSG" );
    }
    av.mod_moves( -move_cost );
    auto pool_it = av_move_pool.find( sid );
    if( pool_it == av_move_pool.end() ) {
        pool_it = av_move_pool.insert( { sid, av.get_speed() } ).first;
    }
    pool_it->second = std::max( 0, av.get_moves() );
    av_mark_acted( sid );
    if( br.did_bash && br.success ) {
        netplay::host_send_event_fmt_to_sid(
            sid, "You smash the %s.", { mp_ter_arg( here, target ) },
            static_cast<int>( m_good ) );
    } else if( br.did_bash ) {
        netplay::host_send_event_fmt_to_sid(
            sid, "You hit %s", { mp_ter_arg( here, target ) },
            static_cast<int>( m_info ) );
    }
    if( pool_it->second <= 0 && !netplay::host_session_afk( sid ) &&
        !netplay::long_wait_active() ) {
        av_waiting_for_turn[sid] = true;
        netplay::host_send_hover_to_sid( sid, netplay::fork_text( "Waiting for other players..." ) );
    } else {
        netplay::host_send_hover_to_sid( sid, "" );
    }
    mp_forward_new_messages( sid, msg_before );
    av_send_session_picture( sid, av.pos_bub(), &av );
}

static void mp_send_vehicle_menu( int sid, npc &av );
static void mp_send_engine_menu( int sid, npc &av );

void host_pump_client_actions()
{
    if( !host_is_running() ) {
        return;
    }
    host_region_sync();
    // DDA MP v4.0a-357 test hook: give the host a movement key on a timer so
    // automated runs advance world turns without touching the OS window.
    if( const char *test_step = std::getenv( "DDA_MP_TEST_HOST_STEP" );
        test_step != nullptr && test_step[0] != '\0' ) {
        static int mp_step_left = std::atoi( test_step );
        static int mp_step_dir = 0;
        static auto mp_step_last =
            std::chrono::steady_clock::now() - std::chrono::seconds( 10 );
        const auto mp_step_now = std::chrono::steady_clock::now();
        bool split_ready = true;
        if( std::getenv( "DDA_MP_TEST_TELEPORT" ) != nullptr ||
            std::getenv( "DDA_MP_TEST_SPLIT_TRACE" ) != nullptr ) {
            split_ready = false;
            for( int sid : netplay::host_session_ids() ) {
                if( netplay::host_session_region_split( sid ) ) {
                    split_ready = true;
                    break;
                }
            }
        }
        if( mp_step_left > 0 && host_session_count() > 0 && split_ready &&
            mp_step_now - mp_step_last > std::chrono::seconds( 2 ) ) {
            mp_step_last = mp_step_now;
            --mp_step_left;
            static const int step_dirs[4] = { 2, 4, 1, 3 };
            netplay::host_push_legacy_key( step_dirs[mp_step_dir % 4] );
            ++mp_step_dir;
        }
    }
    // DDA MP v4.0a-310: the stock engine-start activity finishes outside the
    // command handler; forward its messages once the activity is gone.
    for( auto it = av_start_engine_msg.begin(); it != av_start_engine_msg.end(); ) {
        npc *mp_av = av_session_npc( it->first );
        static const activity_id mp_act_start_engines( "ACT_START_ENGINES" );
        if( mp_av != nullptr && mp_av->activity &&
            mp_av->activity.id() == mp_act_start_engines ) {
            ++it;
            continue;
        }
        if( mp_av != nullptr ) {
            netplay::host_forward_new_messages( it->first, it->second );
            av_send_status( it->first );
        }
        it = av_start_engine_msg.erase( it );
    }
    // DDA MP v4.0a-80: return the reality bubble to the host player after this
    // pump moved it onto a session avatar (a pending movement burst keeps its
    // own anchor because this flag stays clear).
    bool mp_anchored = false;
    bool mp_any_action = false;
    for( int budget = 0; budget < 8; budget++ ) {
        int sid = 0;
        int action = 0;
        if( !netplay::host_pop_client_action( sid, action ) ) {
            break;
        }
        mp_any_action = true;
        mp_prompt_scope mp_ps( sid );
        const auto sid_it = av_sid_to_npc.find( sid );
        if( sid_it == av_sid_to_npc.end() ) {
            continue;
        }
        shared_ptr_fast<npc> npc_ptr = av_find_npc( sid_it->second );
        if( !npc_ptr || !av_npc_alive( npc_ptr ) ) {
            continue;
        }
        npc *av = npc_ptr.get();
        // DDA MP v4.0a-142: run the action in the avatar's own region.
        region_scope scope( sid );
        g->mp_anchor_map_on( *av, true );
        mp_anchored = true;
        bool changed = false;
        switch( static_cast<action_id>( action ) ) {
            case ACTION_WAIT:
                // Same contract as the WAIT key: spend the pool, redraw.
                av_mark_acted( sid );
                av_move_pool[sid] = 0;
                netplay::host_send_hover_to_sid( sid, "" );
                av_send_session_picture( sid, av_session_center( sid ), npc_ptr.get() );
                continue;
            case ACTION_TOGGLE_RUN: {
                const move_mode_id walk( "walk" );
                const move_mode_id run( "run" );
                const move_mode_id next = av->is_running() ? walk : run;
                const int cost = av->move_mode_switch_cost( av->current_movement_mode(), next );
                av->set_movement_mode( next );
                auto pool_it = av_move_pool.find( sid );
                if( pool_it != av_move_pool.end() ) {
                    pool_it->second = std::max( 0, pool_it->second - cost );
                    av->set_moves( pool_it->second );
                }
                changed = true;
                break;
            }
            case ACTION_TOGGLE_CROUCH: {
                const move_mode_id walk( "walk" );
                const move_mode_id crouch( "crouch" );
                const move_mode_id next = av->is_crouching() ? walk : crouch;
                const int cost = av->move_mode_switch_cost( av->current_movement_mode(), next );
                av->set_movement_mode( next );
                auto pool_it = av_move_pool.find( sid );
                if( pool_it != av_move_pool.end() ) {
                    pool_it->second = std::max( 0, pool_it->second - cost );
                    av->set_moves( pool_it->second );
                }
                changed = true;
                break;
            }
            case ACTION_TOGGLE_PRONE: {
                const move_mode_id walk( "walk" );
                const move_mode_id prone( "prone" );
                const move_mode_id next = av->is_prone() ? walk : prone;
                const int cost = av->move_mode_switch_cost( av->current_movement_mode(), next );
                av->set_movement_mode( next );
                auto pool_it = av_move_pool.find( sid );
                if( pool_it != av_move_pool.end() ) {
                    pool_it->second = std::max( 0, pool_it->second - cost );
                    av->set_moves( pool_it->second );
                }
                changed = true;
                break;
            }
            case ACTION_RESET_MOVE: {
                const move_mode_id walk( "walk" );
                av->set_movement_mode( walk );
                changed = true;
                break;
            }
            case ACTION_TOGGLE_SAFEMODE: {
                // DDA MP v4.0a-210: safe mode is a host-global setting.
                const bool turning_on = g->safe_mode == SAFE_MODE_OFF;
                g->safe_mode = turning_on ? SAFE_MODE_ON : SAFE_MODE_OFF;
                netplay::host_send_event_fmt_to_sid(
                    sid, turning_on ? "Safe mode ON!" : "Safe mode OFF!", {},
                    static_cast<int>( m_info ) );
                changed = true;
                break;
            }
            case ACTION_TOGGLE_AUTOSAFE:
            case ACTION_TOGGLE_AUTO_FEATURES:
            case ACTION_TOGGLE_AUTO_PULP_BUTCHER:
            case ACTION_TOGGLE_AUTO_MINING:
            case ACTION_TOGGLE_AUTO_FORAGING: {
                const char *option = action == ACTION_TOGGLE_AUTOSAFE ? "AUTOSAFEMODE"
                                     : action == ACTION_TOGGLE_AUTO_FEATURES ? "AUTO_FEATURES"
                                     : action == ACTION_TOGGLE_AUTO_PULP_BUTCHER ? "AUTO_PULP_BUTCHER"
                                     : action == ACTION_TOGGLE_AUTO_MINING ? "AUTO_MINING"
                                     : "AUTO_FORAGING";
                get_options().get_option( option ).setNext();
                get_options().save();
                netplay::host_send_event_fmt_to_sid(
                    sid, "Set %s to %s.",
                    { get_options().get_option( option ).getMenuText(),
                      get_options().get_option( option ).getValueName() },
                    static_cast<int>( m_info ) );
                changed = true;
                break;
            }
            case ACTION_TOGGLE_AUTO_TRAVEL_MODE:
                g->auto_travel_mode = !g->auto_travel_mode;
                netplay::host_send_event_fmt_to_sid(
                    sid, g->auto_travel_mode ? "Auto travel mode ON!" : "Auto travel mode OFF!",
                    {}, static_cast<int>( m_info ) );
                changed = true;
                break;
            case ACTION_IGNORE_ENEMY:
                g->safe_mode = SAFE_MODE_ON;
                netplay::host_send_event_fmt_to_sid(
                    sid, "Ignoring enemy!", {}, static_cast<int>( m_info ) );
                changed = true;
                break;
            case ACTION_TOGGLE_THIEF_MODE: {
                // DDA MP v4.0a-200: THIEF_MODE is a per-character value, so the
                // session avatar can cycle it like the host player does.
                const std::string mode = av->get_value( "THIEF_MODE" ).str();
                std::string next = "THIEF_ASK";
                std::string msgid;
                if( mode == "THIEF_ASK" ) {
                    next = "THIEF_HONEST";
                    msgid = "Thief mode: Always Honest - you will not pick up others' belongings.";
                } else if( mode == "THIEF_HONEST" ) {
                    next = "THIEF_STEAL";
                    msgid = "Thief mode: Always Steal - you will pick up others' belongings without prompting.";
                } else if( mode == "THIEF_STEAL" ) {
                    next = "THIEF_ASK";
                    msgid = "Thief mode: Default - you will be prompted when picking up owned items.";
                }
                av->set_value( "THIEF_MODE", next );
                if( msgid.empty() ) {
                    netplay::host_send_event_fmt_to_sid(
                        sid, "THIEF_MODE CONTAINED BAD VALUE [ %s ]!", { mode },
                        static_cast<int>( m_info ) );
                } else {
                    netplay::host_send_event_fmt_to_sid(
                        sid, msgid, {}, static_cast<int>( m_info ) );
                }
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "thief mode sid=%d value=%s\n", sid, next.c_str() );
                    std::fclose( f );
                }
                changed = true;
                break;
            }
            case ACTION_CYCLE_MOVE:
            case ACTION_CYCLE_MOVE_REVERSE: {
                // DDA MP v4.0a-181: the action-menu cycle entry used to fall
                // through to "not available". NPC avatars have no desired-mode
                // machinery, so cycle the effective mode directly.
                const move_mode_id walk( "walk" );
                const move_mode_id run( "run" );
                const move_mode_id crouch( "crouch" );
                const move_mode_id prone( "prone" );
                move_mode_id next = walk;
                if( action == ACTION_CYCLE_MOVE_REVERSE ) {
                    if( av->is_prone() ) {
                        next = walk;
                    } else if( av->is_crouching() ) {
                        next = prone;
                    } else if( av->is_running() ) {
                        next = crouch;
                    } else {
                        next = prone;
                    }
                } else {
                    if( av->is_running() ) {
                        next = crouch;
                    } else if( av->is_crouching() ) {
                        next = prone;
                    } else if( av->is_prone() ) {
                        next = walk;
                    } else {
                        next = run;
                    }
                }
                const int cost = av->move_mode_switch_cost( av->current_movement_mode(), next );
                av->set_movement_mode( next );
                auto pool_it = av_move_pool.find( sid );
                if( pool_it != av_move_pool.end() ) {
                    pool_it->second = std::max( 0, pool_it->second - cost );
                    av->set_moves( pool_it->second );
                }
                if( mp_diag_enabled() ) {
                    if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f, "action: cycle move sid=%d mode=%s\n",
                                      sid, av->current_movement_mode().str().c_str() );
                        std::fclose( f );
                    }
                }
                changed = true;
                break;
            }
            case ACTION_MOVE_UP:
            case ACTION_MOVE_DOWN: {
                // DDA MP v4.0a-124: stairs for a session avatar. The map's
                // z slices around the bubble are already loaded, and the
                // client rebuilds its native bubble around the streamed
                // origin, so changing the avatar's absolute z is enough.
                map &here = get_map();
                const int dz = action == ACTION_MOVE_UP ? 1 : -1;
                const tripoint_bub_ms pos = av->pos_bub();
                const bool has_stairs = dz > 0
                                        ? ( here.has_flag( ter_furn_flag::TFLAG_GOES_UP, pos ) ||
                                            here.has_flag( ter_furn_flag::TFLAG_RAMP_UP, pos ) )
                                        : ( here.has_flag( ter_furn_flag::TFLAG_GOES_DOWN, pos ) ||
                                            here.has_flag( ter_furn_flag::TFLAG_RAMP_DOWN, pos ) );
                if( !has_stairs ) {
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                        std::fprintf( f, "test stairs blocked sid=%d dz=%d pos=%d,%d,%d\n",
                                      sid, dz, pos.x(), pos.y(), pos.z() );
                        std::fclose( f );
                    }
                    netplay::host_send_event_to_sid(
                        sid, dz > 0 ? _( "You can't go up here!" )
                        : _( "You can't go down here!" ),
                        static_cast<int>( m_info ) );
                    break;
                }
                if( av->is_mounted() ) {
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                        std::fprintf( f, "test stairs blocked sid=%d dz=%d mounted=1\n",
                                      sid, dz );
                        std::fclose( f );
                    }
                    netplay::host_send_event_to_sid(
                        sid, _( "You can't use stairs while mounted." ),
                        static_cast<int>( m_info ) );
                    break;
                }
                const tripoint_bub_ms dest = pos + tripoint_rel_ms( 0, 0, dz );
                if( !here.inbounds( dest ) || !here.passable( dest ) ) {
                    netplay::host_send_event_to_sid(
                        sid, netplay::fork_text( "The way is blocked." ), static_cast<int>( m_info ) );
                    break;
                }
                tripoint_abs_ms new_abs = av->pos_abs();
                new_abs.z() += dz;
                av->setpos( new_abs, false );
                // Same post-step rules as a walked move: traps, fields and
                // player-only on-move effects apply on the new z-level too.
                here.creature_on_trap( *av );
                here.creature_in_field( *av );
                g->on_move_effects( *av );
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f, "test stairs moved sid=%d dz=%d from_z=%d to_z=%d ramp=%d\n",
                                  sid, dz, pos.z(), av->pos_bub().z(),
                                  here.has_flag( ter_furn_flag::TFLAG_RAMP_UP, pos ) ? 1 : 0 );
                    std::fclose( f );
                }
                const int stair_cost = to_moves<int>( 1_seconds );
                auto pool_it = av_move_pool.find( sid );
                if( pool_it == av_move_pool.end() ) {
                    pool_it = av_move_pool.insert( { sid, av->get_speed() } ).first;
                }
                pool_it->second = std::max( 0, pool_it->second - stair_cost );
                av->set_moves( pool_it->second );
                av_mark_acted( sid );
                netplay::host_send_event_to_sid(
                    sid, dz > 0 ? netplay::fork_text( "You go up the stairs." ) : netplay::fork_text( "You go down the stairs." ),
                    static_cast<int>( m_info ) );
                if( pool_it->second <= 0 && !netplay::host_session_afk( sid ) &&
                    !netplay::long_wait_active() ) {
                    av_waiting_for_turn[sid] = true;
                    netplay::host_send_hover_to_sid( sid, netplay::fork_text( "Waiting for other players..." ) );
                } else {
                    netplay::host_send_hover_to_sid( sid, "" );
                }
                av_send_session_picture( sid, av->pos_bub(), npc_ptr.get() );
                changed = true;
                break;
            }
            case ACTION_CONTROL_VEHICLE: {
                // DDA MP v4.0a-258: mirror game::control_vehicle. The old code
                // unboarded the avatar whenever it was in a vehicle, so ^ on a
                // bicycle seat just stepped off and no control/menu appeared.
                // Search this tile and the adjacent ones for working controls,
                // move to that part and take control.
                map &here = get_map();
                const tripoint_bub_ms pos = av->pos_bub();
                mp_ctrl_log( string_format( "ctrl sid=%d pos=%d,%d in=%d drv=%d",
                                            sid, pos.x(), pos.y(),
                                            av->in_vehicle ? 1 : 0,
                                            av->controlling_vehicle ? 1 : 0 ) );
                if( av->controlling_vehicle ) {
                    bool mp_engine_off = false;
                    if( const optional_vpart_position vp = here.veh_at( pos ) ) {
                        vehicle &veh = vp->vehicle();
                        if( veh.engine_on &&
                            veh.has_engine_type_not( itype_id( "muscle" ), true ) ) {
                            netplay::host_send_event_to_sid(
                                sid, _( "You turn the engine off and let go of the controls." ),
                                static_cast<int>( m_info ) );
                            mp_engine_off = true;
                        }
                        veh.disable_smart_controller_if_needed();
                        veh.stop_engines( here );
                    }
                    if( !mp_engine_off ) {
                        netplay::host_send_event_to_sid(
                            sid, _( "You let go of the controls." ),
                            static_cast<int>( m_info ) );
                    }
                    av->controlling_vehicle = false;
                    changed = true;
                    break;
                }
                auto feature_idx_at = [&]( const tripoint_bub_ms &p,
                                           const std::string &feature ) {
                    const optional_vpart_position vp = here.veh_at( p );
                    return vp ? vp->vehicle().avail_part_with_feature( vp->mount_pos(),
                                                                       feature ) : -1;
                };
                std::optional<tripoint_bub_ms> controls_pos;
                if( feature_idx_at( pos, "CONTROLS" ) >= 0 ) {
                    controls_pos = pos;
                } else {
                    for( const tripoint_bub_ms &p : here.points_in_radius( pos, 1 ) ) {
                        if( p != pos && here.inbounds( p ) &&
                            feature_idx_at( p, "CONTROLS" ) >= 0 ) {
                            controls_pos = p;
                            break;
                        }
                    }
                }
                // DDA MP v4.0a-307: reins parity (CONTROL_ANIMAL + a harnessed
                // animal), like game::control_vehicle.
                bool reins_ok = false;
                if( const optional_vpart_position cur_vp = here.veh_at( pos ) ) {
                    vehicle &cur_veh = cur_vp->vehicle();
                    reins_ok = cur_veh.avail_part_with_feature( cur_vp->mount_pos(),
                               "CONTROL_ANIMAL" ) >= 0 &&
                               cur_veh.has_engine_type( fuel_type_animal, false ) &&
                               cur_veh.get_harnessed_animal( here ) != nullptr;
                }
                if( !controls_pos && !reins_ok ) {
                    mp_ctrl_log( string_format( "ctrl sid=%d no-controls pos=%d,%d",
                                                sid, pos.x(), pos.y() ) );
                    netplay::host_send_event_to_sid(
                        sid, netplay::fork_text( "No vehicle controls found." ),
                        static_cast<int>( m_info ) );
                    break;
                }
                const optional_vpart_position vp = controls_pos ?
                                                   here.veh_at( *controls_pos ) : here.veh_at( pos );
                if( !vp ) {
                    mp_ctrl_log( string_format( "ctrl sid=%d controls-tile-no-veh pos=%d,%d",
                                                sid, pos.x(), pos.y() ) );
                    break;
                }
                vehicle &mp_veh = vp->vehicle();
                mp_ctrl_log( string_format(
                                 "ctrl sid=%d found pos=%d,%d controls=%d,%d veh=%d,%d in=%d",
                                 sid, pos.x(), pos.y(),
                                 controls_pos ? controls_pos->x() : pos.x(),
                                 controls_pos ? controls_pos->y() : pos.y(),
                                 mp_veh.pos_abs().x(), mp_veh.pos_abs().y(),
                                 av->in_vehicle ? 1 : 0 ) );
                // DDA MP v4.0a-307: parity with game::control_vehicle before
                // boarding: locked vehicles, theft confirmation and hands /
                // weapon checks. Prompts go through the session prompt bridge.
                if( mp_veh.is_locked ) {
                    // DDA MP v4.0a-309: vanilla opens interact_with on a locked
                    // vehicle and offers hotwire. Board the session avatar (the
                    // menu's player_inside check needs it) and stream the host
                    // menu; HOTWIRE runs on the host with the session scope.
                    netplay::host_send_event_fmt_to_sid(
                        sid, "The %s is locked.", { mp_veh.name },
                        static_cast<int>( m_info ) );
                    if( controls_pos ) {
                        if( av->in_vehicle && av->pos_bub() != *controls_pos ) {
                            here.unboard_vehicle( av->pos_bub(), false );
                        }
                        av->setpos( here, *controls_pos, false );
                        here.board_vehicle( *controls_pos, av );
                        mp_send_vehicle_menu( sid, *av );
                    }
                    changed = true;
                    break;
                }
                if( !mp_veh.handle_potential_theft( *av ) ) {
                    break;
                }
                const item_location mp_weapon = av->get_wielded_item();
                if( mp_weapon ) {
                    if( av->worn_with_flag( flag_RESTRICT_HANDS ) ) {
                        netplay::host_send_event_to_sid(
                            sid, _( "Something you are wearing hinders the use of both hands." ),
                            static_cast<int>( m_info ) );
                        break;
                    }
                    if( !av->has_two_arms_lifting() || mp_weapon->is_two_handed( *av ) ) {
                        const char *mp_put_away_fmt = !av->has_two_arms_lifting() ?
                            _( "You can't drive because you have to wield a %s.\n\nPut it away?" ) :
                            _( "You can't drive because you have to wield a %s with both hands.\n\nPut it away?" );
                        if( !query_yn( mp_put_away_fmt, mp_weapon->tname() ) ||
                            !av->unwield() ) {
                            break;
                        }
                    }
                }
                if( !controls_pos ) {
                    // Reins: no engine start and no boarding, just control.
                    av->controlling_vehicle = true;
                    netplay::host_send_event_to_sid(
                        sid, _( "You take control of the reins." ),
                        static_cast<int>( m_info ) );
                    changed = true;
                    break;
                }
                if( av->in_vehicle && av->pos_bub() != *controls_pos ) {
                    here.unboard_vehicle( av->pos_bub(), false );
                }
                av->setpos( here, *controls_pos, false );
                here.board_vehicle( *controls_pos, av );
                bool mp_engine_starting = false;
                if( !mp_veh.engine_on ) {
                    // DDA MP v4.0a-310: use the stock engine-start activity
                    // (start time/conditions). Its finish already looks the
                    // vehicle up from the acting character, not the host avatar.
                    av_start_engine_msg[sid] = Messages::generation();
                    mp_veh.start_engines( here, av, true );
                    mp_engine_starting = av->controlling_vehicle;
                    if( !mp_engine_starting ) {
                        // No engine: start_engines returned before taking control.
                        av->controlling_vehicle = false;
                        av_start_engine_msg.erase( sid );
                        changed = true;
                        break;
                    }
                    if( std::getenv( "DDA_MP_TEST_GOLF" ) != nullptr ||
                        std::getenv( "DDA_MP_TEST_HOTWIRE" ) != nullptr ||
                        std::getenv( "DDA_MP_TEST_FAUCET" ) != nullptr ) {
                        // Test shortcut: finish the start activity immediately.
                        for( int guard = 0; guard < 10 && av->activity; ++guard ) {
                            av->set_moves( av->activity.moves_left + 100 );
                            av->process_activity();
                        }
                        netplay::host_forward_new_messages(
                            sid, av_start_engine_msg[sid] );
                        av_start_engine_msg.erase( sid );
                    }
                } else {
                    av->controlling_vehicle = true;
                }
                mp_ctrl_log( string_format(
                                 "ctrl sid=%d take pos=%d,%d veh=%d,%d in=%d drv=%d engine=%d starting=%d",
                                 sid, av->pos_bub().x(), av->pos_bub().y(),
                                 mp_veh.pos_abs().x(), mp_veh.pos_abs().y(),
                                 av->in_vehicle ? 1 : 0, av->controlling_vehicle ? 1 : 0,
                                 mp_veh.engine_on ? 1 : 0, mp_engine_starting ? 1 : 0 ) );
                // start_engines() already queued "You take control..." through
                // the session character; only the engine-already-on path needs
                // the explicit event here.
                if( !mp_engine_starting ) {
                    netplay::host_send_event_fmt_to_sid(
                        sid, "You take control of the %s.", { mp_veh.name },
                        static_cast<int>( m_info ) );
                }
                // DDA MP v4.0a-267: mirror the tail of game::control_vehicle:
                // the driver sees the vehicle live instead of through memory,
                // and no autopilot/follow mode may fight the stick.
                for( const tripoint_abs_ms &mp_target : mp_veh.get_points() ) {
                    av_mem_for( *av ).clear_tile_decoration( mp_target, "vp_" );
                    here.memory_cache_dec_set_dirty( here.get_bub( mp_target ), true );
                }
                mp_veh.is_following = false;
                mp_veh.is_patrolling = false;
                mp_veh.autopilot_on = false;
                mp_veh.is_autodriving = false;
                clear_vehicle_follow_target( mp_veh );
                changed = true;
                break;
            }

            case ACTION_SLEEP: {
                // DDA MP v4.0a-128: the NPC avatar can run the engine's sleep
                // activity; the host keeps turning and the client is skipped
                // by the round gate while it sleeps.
                av->get_comfort_at( av->pos_bub() ).add_try_msgs( *av );
                av->assign_activity( try_sleep_activity_actor( 24_hours ) );
                av_mark_acted( sid );
                netplay::host_send_hover_to_sid( sid, "" );
                av_send_session_picture( sid, av->pos_bub(), npc_ptr.get() );
                changed = true;
                break;
            }

            case ACTION_SELECT_FIRE_MODE: {
                item_location gun = av->get_wielded_item();
                if( gun && gun->is_gun() && gun->gun_all_modes().size() > 1 ) {
                    gun->gun_cycle_mode();
                    netplay::host_send_event_to_sid(
                        sid, string_format( netplay::fork_text( "Firing mode: %s" ),
                                            gun->gun_current_mode()->tname() ),
                        static_cast<int>( m_info ) );
                    changed = true;
                } else {
                    netplay::host_send_event_to_sid(
                        sid, netplay::fork_text( "You are not wielding a multi-mode gun." ),
                        static_cast<int>( m_info ) );
                }
                break;
            }

            case ACTION_SMASH: {
                // DDA MP v4.0a-124: smash the nearest adjacent bashable tile
                // with the avatar's own smash_ability(); the engine resolves
                // damage, sounds, drops and the "you smash" messages, which
                // are relayed to the acting session.
                map &here = get_map();
                const tripoint_bub_ms pos = av->pos_bub();
                static const point smash_offsets[] = {
                    { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 },
                    { 1, -1 }, { 1, 1 }, { -1, 1 }, { -1, -1 }
                };
                std::optional<tripoint_bub_ms> target;
                for( const point &off : smash_offsets ) {
                    const tripoint_bub_ms p( pos + tripoint_rel_ms( off.x, off.y, 0 ) );
                    if( here.inbounds( p ) && mp_has_smash_target( here, p ) ) {
                        target = p;
                        break;
                    }
                }
                if( !target ) {
                    netplay::host_send_event_to_sid(
                        sid, netplay::fork_text( "There's nothing to smash here." ), static_cast<int>( m_info ) );
                    break;
                }
                host_smash_at( sid, *av, *target );
                changed = true;
                break;
            }

            case ACTION_PICKUP:
            case ACTION_PICKUP_ALL:
            case ACTION_LOOT: {
                // The host's own 'g' asks which adjacent tile to pick from
                // when several have items (choose_adjacent_highlight); only the
                // pickup-all key takes everything around. Mirror that: one tile
                // goes straight to the listing, several make the client choose.
                map &here = get_map();
                const tripoint_bub_ms pos = av->pos_bub();
                std::vector<tripoint_bub_ms> tiles;
                for( const tripoint_bub_ms &p : here.points_in_radius( pos, 1 ) ) {
                    if( !here.inbounds( p ) ) {
                        continue;
                    }
                    bool has_items = !here.i_at( p ).empty();
                    if( !has_items ) {
                        // DDA MP v4.0a-362: a cargo-only vehicle tile is a
                        // legitimate pickup source. Previously it was never
                        // offered because only map items were checked.
                        if( const optional_vpart_position vp = here.veh_at( p ) ) {
                            if( const std::optional<vpart_reference> cargo = vp.cargo() ) {
                                has_items = !cargo->items().empty();
                            }
                        }
                    }
                    if( has_items ) {
                        tiles.push_back( p );
                    }
                }
                if( tiles.empty() ) {
                    netplay::host_send_event_to_sid(
                        sid, _( "There is nothing to pick up here." ),
                        static_cast<int>( m_info ) );
                    break;
                }
                if( action == ACTION_PICKUP && tiles.size() > 1 ) {
                    const int gen = ++av_pick_tile_gen[sid];
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                        std::fprintf( f, "pickup tiles sid=%d n=%d gen=%d pos=%d,%d\n",
                                      sid, static_cast<int>( tiles.size() ), gen,
                                      pos.x(), pos.y() );
                        std::fclose( f );
                    }
                    std::string text = std::to_string( gen );
                    for( const tripoint_bub_ms &p : tiles ) {
                        text += "\n" + std::to_string( p.x() - pos.x() ) + " " +
                                std::to_string( p.y() - pos.y() );
                    }
                    netplay::host_send_pickup_tiles_to_sid( sid, text );
                    break;
                }
                mp_send_pickup_listing( sid, *av, tiles );
                break;
            }

            case ACTION_EXAMINE:
            case ACTION_EXAMINE_AND_PICKUP: {
                // DDA MP v4.0a-119: the client cannot run game::examine (it
                // acts on the host player), so examine the nearest adjacent
                // tile the engine itself marks examinable, with the avatar as
                // the examining character. The engine's messages are relayed.
                map &here = get_map();
                const tripoint_bub_ms pos = av->pos_bub();
                static const point examine_offsets[] = {
                    { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 },
                    { 1, -1 }, { 1, 1 }, { -1, 1 }, { -1, -1 }
                };
                std::optional<tripoint_bub_ms> target;
                for( const point &off : examine_offsets ) {
                    const tripoint_bub_ms p( pos + tripoint_rel_ms( off.x, off.y, 0 ) );
                    if( !here.inbounds( p ) ) {
                        continue;
                    }
                    if( here.has_furn( p ) && here.furn( p ).obj().can_examine( p ) ) {
                        target = p;
                        break;
                    }
                    if( here.ter( p ).obj().can_examine( p ) ) {
                        target = p;
                        break;
                    }
                    if( !here.tr_at( p ).is_null() ) {
                        target = p;
                        break;
                    }
                }
                if( !target ) {
                    netplay::host_send_event_to_sid(
                        sid, _( "There is nothing that can be examined nearby." ),
                        static_cast<int>( m_info ) );
                    break;
                }
                const std::size_t msg_before = Messages::generation();
                const tripoint_bub_ms p = *target;
                mp_player_character_scope player_scope( *av );
                if( here.has_furn( p ) && here.furn( p ).obj().can_examine( p ) ) {
                    here.furn( p ).obj().examine( *av, p );
                } else if( here.ter( p ).obj().can_examine( p ) ) {
                    here.ter( p ).obj().examine( *av, p );
                }
                if( !here.tr_at( p ).is_null() ) {
                    here.tr_at( p ).examine( p, *av );
                }
                if( action == ACTION_EXAMINE_AND_PICKUP && !here.i_at( p ).empty() ) {
                    std::vector<tripoint_bub_ms> one{ p };
                    mp_send_pickup_listing( sid, *av, one );
                }
                mp_forward_new_messages( sid, msg_before );
                changed = true;
                break;
            }

            case ACTION_OPEN:
            case ACTION_CLOSE: {
                // Same engine calls the local player's ACTION_OPEN/CLOSE end
                // up in: map::open_door / map::close_door, but for the client's
                // avatar instead of the host player. The target is the nearest
                // adjacent tile the engine itself accepts (cardinals first).
                map &here = get_map();
                const bool opening = action == ACTION_OPEN;
                const tripoint_bub_ms pos = av->pos_bub();
                const bool inside = !here.is_outside( pos );
                static const point offsets[] = {
                    { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 },
                    { 1, -1 }, { 1, 1 }, { -1, 1 }, { -1, -1 }
                };
                std::optional<tripoint_bub_ms> target;
                for( const point &off : offsets ) {
                    const tripoint_bub_ms p( pos + tripoint_rel_ms( off.x, off.y, 0 ) );
                    if( !here.inbounds( p ) ) {
                        continue;
                    }
                    if( opening ? here.open_door( *av, p, inside, /*check_only=*/true )
                        : here.close_door( p, inside, /*check_only=*/true ) ) {
                        target = p;
                        break;
                    }
                }
                if( !target ) {
                    netplay::host_send_event_to_sid(
                        sid, opening ? _( "There is nothing that can be opened nearby." )
                        : _( "There is nothing that can be closed nearby." ),
                        static_cast<int>( m_info ) );
                    break;
                }
                const std::size_t msg_before = Messages::generation();
                if( opening ) {
                    here.open_door( *av, *target, inside, /*check_only=*/false );
                } else {
                    here.close_door( *target, inside, /*check_only=*/false );
                }
                // DDA MP v4.0a-378: engine lines from the action belong to the
                // client, also while both players share one bubble.
                mp_forward_new_messages( sid, msg_before );
                // Same turn cost as the local action's activity.
                av->set_moves( std::max( 0, av->get_moves() - to_moves<int>( 1_seconds ) ) );
                auto cpool_it = av_move_pool.find( sid );
                if( cpool_it != av_move_pool.end() ) {
                    cpool_it->second = std::max( 0, cpool_it->second -
                                                 to_moves<int>( 1_seconds ) );
                }
                changed = true;
                break;
            }
            default:
                netplay::host_send_event_to_sid(
                    sid, _( "That action is not available to netplay clients yet." ),
                    static_cast<int>( m_info ) );
                break;
        }
        if( changed ) {
            if( action == ACTION_OPEN || action == ACTION_CLOSE ) {
                // These spend a turn on the host side; count the session as
                // acted so the host's parity gate is not blocked by a door.
                av_mark_acted( sid );
            }
            av_send_status( sid );
        }
    }
    // DDA MP v4.0a-97: 'g' with items on several tiles - the client picked one.
    for( int budget = 0; budget < 4; budget++ ) {
        int psid = 0;
        int generation = 0;
        int dx = 0;
        int dy = 0;
        if( !netplay::host_pop_pickup_tile( psid, generation, dx, dy ) ) {
            break;
        }
        const auto gen_it = av_pick_tile_gen.find( psid );
        if( gen_it == av_pick_tile_gen.end() || generation != gen_it->second ) {
            netplay::host_send_event_to_sid(
                psid, _( "The tiles changed. Press pickup again." ),
                static_cast<int>( m_info ) );
            continue;
        }
        // DDA MP v4.0a-307: only adjacent tiles, like the stock pickup UI.
        if( std::abs( dx ) > 1 || std::abs( dy ) > 1 ) {
            netplay::host_send_event_to_sid(
                psid, _( "That tile is too far away." ), static_cast<int>( m_info ) );
            continue;
        }
        const auto tsid_it = av_sid_to_npc.find( psid );
        if( tsid_it == av_sid_to_npc.end() ) {
            continue;
        }
        shared_ptr_fast<npc> tnpc = av_find_npc( tsid_it->second );
        if( !tnpc || !av_npc_alive( tnpc ) ) {
            continue;
        }
        g->mp_anchor_map_on( *tnpc, true );
        mp_anchored = true;
        const tripoint_bub_ms tp = tnpc->pos_bub() + tripoint_rel_ms( dx, dy, 0 );
        std::vector<tripoint_bub_ms> one{ tp };
        mp_send_pickup_listing( psid, *tnpc, one );
    }
    // DDA MP v4.0a-90: pickup rows chosen in the client's own selector.
    for( int budget = 0; budget < 4; budget++ ) {
        int psid = 0;
        int generation = 0;
        int equip = 0;
        std::vector<int> nodes;
        std::string uid_data;
        if( !netplay::host_pop_pickup_action( psid, generation, nodes, equip, uid_data ) ) {
            break;
        }
        // DDA MP v4.0a-378: pickup runs the engine's own take/wield/wear for
        // the session avatar; its global lines must reach that client, not the
        // host's log (they did while both players shared a bubble).
        mp_msg_forward_guard mp_messages( psid, Messages::generation() );
        const auto nodes_it = av_pick_nodes.find( psid );
        if( nodes_it == av_pick_nodes.end() || generation != av_pick_gen[psid] ) {
            netplay::host_send_event_to_sid(
                psid, _( "The item list changed. Reopen it and try again." ),
                static_cast<int>( m_info ) );
            continue;
        }
        const auto sid_it = av_sid_to_npc.find( psid );
        if( sid_it == av_sid_to_npc.end() ) {
            continue;
        }
        shared_ptr_fast<npc> npc_ptr = av_find_npc( sid_it->second );
        if( !npc_ptr || !av_npc_alive( npc_ptr ) ) {
            continue;
        }
        g->mp_anchor_map_on( *npc_ptr, true );
        mp_anchored = true;
        map &here = get_map();
        drop_locations what;
        // DDA MP v4.0a-307: prefer the stable uids the client sends with the
        // selection. Node indices remain the fallback for older clients.
        std::vector<std::pair<int64_t, int>> want_uids;
        if( !uid_data.empty() ) {
            std::size_t upos = 0;
            while( upos <= uid_data.size() ) {
                const std::size_t q = uid_data.find( '\x1f', upos );
                const std::string part = uid_data.substr(
                                             upos, q == std::string::npos ?
                                             std::string::npos : q - upos );
                if( !part.empty() ) {
                    try {
                        const std::size_t colon = part.find( ':' );
                        const std::string uid_part =
                            colon == std::string::npos ? part : part.substr( 0, colon );
                        const int count = colon == std::string::npos ? 1 :
                                          std::max( 1, std::atoi( part.c_str() + colon + 1 ) );
                        want_uids.emplace_back( std::stoll( uid_part ), count );
                    } catch( ... ) {
                    }
                }
                if( q == std::string::npos ) {
                    break;
                }
                upos = q + 1;
            }
        }
        std::vector<std::pair<const av_pick_row *, int>> picked;
        if( !want_uids.empty() ) {
            for( const std::pair<int64_t, int> &want : want_uids ) {
                for( const av_pick_row &row : nodes_it->second ) {
                    if( row.uid == want.first ) {
                        picked.emplace_back( &row, want.second );
                        break;
                    }
                }
            }
        } else {
            for( const int node : nodes ) {
                if( node < 0 || node >= static_cast<int>( nodes_it->second.size() ) ) {
                    continue;
                }
                picked.emplace_back( &nodes_it->second[node], 1 );
            }
        }
        for( const std::pair<const av_pick_row *, int> &pick : picked ) {
            const av_pick_row &row = *pick.first;
            const int want_count = pick.second;
            const tripoint_bub_ms p = here.get_bub( row.pos );
            if( !here.inbounds( p ) ) {
                continue;
            }
            // The map may have changed since the listing; re-find the exact
            // item by uid, or by type for older listings.
            const auto try_pick = [&]( item & it, item_location loc, int count ) {
                if( craft_reservation::contains_reserved_or_live_craft( it ) ) {
                    return false;
                }
                const int avail = it.count_by_charges() ? it.charges : it.count();
                const int take = it.count_by_charges()
                                 ? std::clamp( count, 1, std::max( 1, avail ) )
                                 : 1;
                // DDA MP v4.0a-237: only a plain "take" has to fit the
                // inventory. Wielding/wearing from the pickup menu goes
                // straight from the map (like the host's pickup_selector),
                // so a backpack that does not fit in the pockets can still be
                // worn - the old stash check refused it with "You can't carry
                // anything more.".
                if( equip == 0 ) {
                    // DDA MP v4.0a-362: test the selected quantity, not the
                    // whole stack (partial pickup of a heavy stack).
                    item stash_check = it;
                    if( stash_check.count_by_charges() ) {
                        stash_check.charges = take;
                    }
                    if( !npc_ptr->can_stash( stash_check ) ) {
                        return false;
                    }
                } else if( equip == 1 ) {
                    const ret_val<void> rv = npc_ptr->can_wield( it );
                    if( !rv.success() ) {
                        netplay::host_send_event_to_sid( psid, rv.str(),
                                                         static_cast<int>( m_info ) );
                        return false;
                    }
                } else {
                    const ret_val<void> rv = npc_ptr->can_wear( it );
                    if( !rv.success() ) {
                        netplay::host_send_event_to_sid( psid, rv.str(),
                                                         static_cast<int>( m_info ) );
                        return false;
                    }
                }
                what.emplace_back( std::move( loc ), take );
                return true;
            };
            const auto matches_row = [&]( const item & it ) {
                return row.uid != 0 ? it.uid().get_value() == row.uid :
                       it.typeId().str() == row.type;
            };
            bool took = false;
            for( item &it : here.i_at( p ) ) {
                if( !matches_row( it ) ) {
                    continue;
                }
                if( try_pick( it, item_location( map_cursor( p ), &it ), want_count ) ) {
                    took = true;
                    break;
                }
            }
            if( !took ) {
                // DDA MP v4.0a-359: the row may live in vehicle cargo.
                if( const optional_vpart_position vp = here.veh_at( p ) ) {
                    if( const std::optional<vpart_reference> cargo = vp.cargo() ) {
                        vehicle &veh = cargo->vehicle();
                        vehicle_cursor cursor( veh, cargo->part_index() );
                        vehicle_stack stack = cargo->items();
                        for( item &it : stack ) {
                            if( !matches_row( it ) ) {
                                continue;
                            }
                            if( try_pick( it, item_location( cursor, &it ), want_count ) ) {
                                took = true;
                                break;
                            }
                        }
                    }
                }
            }
        }
        if( what.empty() ) {
            if( equip == 0 ) {
                netplay::host_send_event_to_sid(
                    psid, netplay::fork_text( "You can't carry anything more." ),
                    static_cast<int>( m_info ) );
            }
            continue;
        }
        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
            const item *mp_picked = what.empty() ? nullptr : what.front().first.get_item();
            std::fprintf( f,
                          "pickup take sid=%d gen=%d nodes=%d uids=%d what=%d equip=%d "
                          "uid=%lld dmg=%d take=%d\n",
                          psid, generation, static_cast<int>( nodes.size() ),
                          static_cast<int>( want_uids.size() ),
                          static_cast<int>( what.size() ), equip,
                          mp_picked ? static_cast<long long>( mp_picked->uid().get_value() ) : 0LL,
                          mp_picked ? mp_picked->damage() : -1,
                          what.empty() ? 0 : what.front().second );
            std::fclose( f );
        }
        if( equip != 0 ) {
            // DDA MP v4.0a-237: wield/wear straight from the map with the same
            // activity the host's pickup selector uses. No stash step, so an
            // item that does not fit in the pockets can still be taken in
            // hand or worn.
            const item_location loc = what.front().first;
            if( equip == 1 ) {
                npc_ptr->assign_activity( wield_activity_actor( loc, loc->count() ) );
            } else {
                std::vector<item_location> items{ loc };
                std::vector<int> quantities{ 0 };
                npc_ptr->assign_activity( wear_activity_actor( items, quantities ) );
            }
            npc_ptr->set_moves( std::max( npc_ptr->get_moves(), 1000 ) );
            for( int guard = 0; guard < 100 && npc_ptr->activity; guard++ ) {
                npc_ptr->process_activity();
            }
            if( npc_ptr->activity ) {
                npc_ptr->cancel_activity();
            }
            if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                std::fprintf( f, "pickup equip sid=%d equip=%d armed=%d worn=%d\n",
                              psid, equip, npc_ptr->is_armed() ? 1 : 0,
                              static_cast<int>( npc_ptr->worn.size() ) );
                std::fclose( f );
            }
        } else {
            // The vanilla pickup activity runs for npcs as of v4.0a-90; finish
            // it while the bubble is anchored so no item_location outlives the
            // call.
            static const activity_id mp_act_pickup( "ACT_PICKUP" );
            npc_ptr->pick_up( what );
            npc_ptr->set_moves( std::max( npc_ptr->get_moves(), 1000 ) );
            for( int guard = 0;
                 guard < 100 && npc_ptr->activity && npc_ptr->activity.id() == mp_act_pickup;
                 guard++ ) {
                npc_ptr->process_activity();
            }
            if( npc_ptr->activity && npc_ptr->activity.id() == mp_act_pickup ) {
                npc_ptr->cancel_activity();
            }
        }
        // Picking items up takes a turn; count the session as acted.
        av_mark_acted( psid );
        av_send_status( psid );
    }
    if( mp_any_action ) {
        mp_mark_host_view_dirty();
    }
    if( mp_anchored ) {
        g->mp_anchor_map_on( get_avatar() );
    }
}

/* DDA MP v4.1: known intent ids are demultiplexed into the typed queues by the
 * reader thread. Anything left here has no handler yet; report it once instead
 * of dropping the player's order silently. */
/* DDA MP v4.0a-171: butcher the corpse on a tile for a session avatar. The
 * stock game::butcher() drives the host avatar and opens selection menus, so
 * the netplay host starts the butchery activity directly: the first corpse on
 * the tile, full butchery, same tool and mood checks as the stock action. */
static void host_butcher_at( int sid, npc &av, const tripoint_bub_ms &pos, int pick = 0 )
{
    static const quality_id qual_butcher( "BUTCHER" );
    static const quality_id qual_cut_fine( "CUT_FINE" );
    map &here = get_map();
    std::vector<item *> corpses;
    for( item &it : here.i_at( pos ) ) {
        if( it.is_corpse() ) {
            corpses.push_back( &it );
        }
    }
    if( corpses.empty() ) {
        if( netplay::mp_diag_enabled() ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "butcher: no corpse at %d,%d\n", pos.x(), pos.y() );
                std::fclose( f );
            }
        }
        av.add_msg_if_player( m_info, _( "There are no corpses here to butcher." ) );
        return;
    }
    item *corpse = corpses[std::min<int>( std::max( 0, pick ),
                                          static_cast<int>( corpses.size() ) - 1 )];
    const int factor = av.max_quality( qual_butcher, PICKUP_RANGE );
    const int factor_d = av.max_quality( qual_cut_fine, PICKUP_RANGE );
    if( factor == INT_MIN && factor_d == INT_MIN ) {
        av.add_msg_if_player( m_info, _( "You don't have a butchering tool." ) );
        return;
    }
    if( !av.has_morale_to_craft() ) {
        av.add_msg_if_player( m_info,
                              _( "You are not in the mood and the prospect of guts and blood on your hands convinces you to turn away." ) );
        return;
    }
    item_location corpse_loc( map_cursor( pos ), corpse );
    av.assign_activity( butchery_activity_actor( butchery_data( corpse_loc, butcher_type::FULL ) ) );
    if( netplay::mp_diag_enabled() ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "butcher: activity started sid=%d corpse=%s\n", sid,
                          corpse->tname().c_str() );
            std::fclose( f );
        }
    }
    av_mark_acted( sid );
    netplay::host_send_hover_to_sid( sid, "" );
    av_send_session_picture( sid, av.pos_bub(), &av );
}

/* DDA MP v4.0a-174: co-op assistance.
 *
 * A player standing next to another player who is busy with a long activity
 * (crafting, butchering, disassembly, construction) can offer to help. The
 * helping player is registered here; crafting reads the resulting speed
 * multiplier from help_speed_factor(), the butchering activity is advanced by
 * the per-turn bonus below, and both characters practice the relevant skill.
 * The registry is main-thread only, like the rest of the host glue. */
static std::map<int, int> mp_help_pairs; // helper character id -> target character id
static int mp_help_tick = 0;
/// DDA MP v4.0a-189: one active network dialogue per client session.
static std::map<int, std::unique_ptr<dialogue>> mp_dialogues;
/// DDA MP v4.0a-191/357: missions assigned to each session avatar. Keyed by
/// the avatar's npc/character id, not by the transport sid: a reconnect gets a
/// new sid, and a respawn gets a new character. The engine's mission storage
/// is avatar-only, so the host keeps this list and streams it as a journal.
static std::map<int, std::vector<mission *>> mp_session_missions;

static std::vector<mission *> &session_missions_for( npc &av )
{
    return mp_session_missions[av.getID().get_value()];
}

/* Rebuild the avatar's list from the engine's active world missions. Used on
 * bind/resume so a reconnect sees the missions it accepted before the crash. */
static void rebuild_session_missions( npc &av )
{
    std::vector<mission *> &missions = session_missions_for( av );
    missions.clear();
    for( mission *m : mission::get_all_active() ) {
        if( m != nullptr && m->get_assigned_player_id() == av.getID() ) {
            missions.push_back( m );
        }
    }
}

static void clear_session_missions_for( int npc_id )
{
    mp_session_missions.erase( npc_id );
}

bool host_send_native_missions( int sid )
{
    npc *av = av_session_npc( sid );
    std::ostringstream os;
    JsonOut js( os );
    js.start_array();
    if( av != nullptr ) {
        for( mission *m : session_missions_for( *av ) ) {
            if( m != nullptr ) {
                m->serialize( js );
            }
        }
    }
    js.end_array();
    return host_send_event_to_sid( sid, os.str(), EVENT_MISSION_NATIVE );
}

void host_note_session_mission( Character &who, mission *m )
{
    if( m == nullptr || !who.getID().is_valid() ) {
        return;
    }
    std::vector<mission *> &missions = mp_session_missions[who.getID().get_value()];
    if( std::find( missions.begin(), missions.end(), m ) == missions.end() ) {
        missions.push_back( m );
    }
}

void host_remove_session_mission( Character &who, mission *m )
{
    if( m == nullptr || m->get_assigned_player_id() != who.getID() ) {
        return;
    }
    for( auto &entry : mp_session_missions ) {
        std::vector<mission *> &missions = entry.second;
        const auto it = std::find( missions.begin(), missions.end(), m );
        if( it != missions.end() ) {
            missions.erase( it );
            break;
        }
    }
    m->remove_active_world_mission( *m );
}
/// DDA MP v4.0a-193/357: custom barter lists per session. Never keep a raw
/// item pointer across the client's think time; resolve the carrier + engine
/// item uid when the client actually buys or sells.
struct mp_trade_entry {
    character_id carrier;
    std::string uid;
    int price = 0;
    int count = 1;
    bool charge = false;
};
static std::map<int, std::vector<mp_trade_entry>> mp_trade_items;
static std::map<int, int> mp_trade_mode;
static std::map<int, int> mp_trade_npc_id;
/// DDA MP v4.0a-194: mission-reward credit usable in the barter window.
static std::map<int, int> mp_trade_credit;
/// DDA MP v4.0a-180: progress line shown at the top of the host's screen while
/// the host itself is helping a client. Empty when the host is not helping.
static std::string mp_host_help_hint;

const std::string &host_help_hint()
{
    return mp_host_help_hint;
}

void host_help_shutdown()
{
    mp_help_pairs.clear();
    mp_host_help_hint.clear();
    mp_dialogues.clear();
    mp_session_missions.clear();
    mp_trade_items.clear();
    mp_trade_mode.clear();
    mp_trade_npc_id.clear();
    mp_trade_credit.clear();
}

/* DDA MP v4.0a-357: drop every per-sid binding and queue. Called when the
 * host leaves the world (quit/quickload/death) so a recycled npc id from a
 * newly loaded save can never inherit a still-connected client's session, and
 * so stale mission/item/menu pointers do not survive the world teardown. */
static void mp_clear_vehicle_follow_targets();

void host_avatars_shutdown()
{
    av_sid_to_npc.clear();
    av_death_notified.clear();
    av_speed_cache.clear();
    av_repair_pending.clear();
    av_construct_pending.clear();
    av_inv_nodes.clear();
    av_inv_gen.clear();
    av_pick_nodes.clear();
    av_pick_gen.clear();
    av_pick_tile_gen.clear();
    av_vehicle_menu_off.clear();
    av_drive_view_state.clear();
    av_session_avatar_flow.clear();
    av_acted_since_tick.clear();
    av_move_pool.clear();
    av_start_engine_msg.clear();
    av_waiting_for_turn.clear();
    av_trade_pending.clear();
    mp_dialogues.clear();
    mp_session_missions.clear();
    mp_trade_items.clear();
    mp_trade_mode.clear();
    mp_trade_npc_id.clear();
    mp_trade_credit.clear();
    mp_help_pairs.clear();
    mp_host_help_hint.clear();
    mp_clear_vehicle_follow_targets();
}

static Character *mp_character_by_id( int id )
{
    if( get_avatar().getID().get_value() == id ) {
        return &get_avatar();
    }
    for( npc &guy : g->all_npcs() ) {
        if( guy.getID().get_value() == id ) {
            return &guy;
        }
    }
    return nullptr;
}

static bool mp_helpable_activity( const player_activity &act )
{
    const std::string id = act.id().str();
    return id == "ACT_CRAFT" || id == "ACT_BUTCHER" || id == "ACT_BUTCHER_FULL" ||
           id == "ACT_DISASSEMBLE" || id == "ACT_BUILD";
}

static std::string mp_help_activity_msgid( const player_activity &act )
{
    const std::string id = act.id().str();
    if( id == "ACT_BUTCHER" || id == "ACT_BUTCHER_FULL" ) {
        return "butchering";
    }
    if( id == "ACT_DISASSEMBLE" ) {
        return "disassembly";
    }
    if( id == "ACT_BUILD" ) {
        return "construction";
    }
    return "crafting";
}

static std::string mp_help_activity_name( const player_activity &act )
{
    return fork_text( mp_help_activity_msgid( act ).c_str() );
}

/* DDA MP v4.0a-175: the helper sees the target's progress at the top like the
 * busy player does. Percent comes from the craft item's counter or, for the
 * time-based activities, from the remaining moves. */
static std::string mp_activity_progress( const Character &who )
{
    const player_activity &act = who.activity;
    if( !act ) {
        return std::string();
    }
    const std::string id = act.id().str();
    const std::string name = mp_help_activity_name( act );
    int pct = -1;
    if( id == "ACT_CRAFT" && !act.targets.empty() && act.targets.front() ) {
        pct = act.targets.front()->item_counter / 100000; // 1e7 -> percent
    } else if( act.moves_total > 0 && act.moves_total < 100000000 ) {
        pct = 100 - static_cast<int>( static_cast<long long>( act.moves_left ) * 100 /
                                      act.moves_total );
    }
    if( pct < 0 ) {
        return name;
    }
    return string_format( "%s: %d%%", name, std::clamp( pct, 0, 100 ) );
}

static skill_id mp_help_skill( const player_activity &act )
{
    static const skill_id survival( "survival" );
    static const skill_id fabrication( "fabrication" );
    const std::string id = act.id().str();
    if( id == "ACT_BUTCHER" || id == "ACT_BUTCHER_FULL" ) {
        return survival;
    }
    if( id == "ACT_CRAFT" && !act.targets.empty() && act.targets.front() ) {
        const recipe &rec = act.targets.front()->get_making();
        if( !rec.skill_used.is_null() ) {
            return rec.skill_used;
        }
    }
    return fabrication;
}

bool is_helping( const Character *helper, const Character *target )
{
    if( helper == nullptr || target == nullptr ) {
        return false;
    }
    const auto it = mp_help_pairs.find( helper->getID().get_value() );
    return it != mp_help_pairs.end() && it->second == target->getID().get_value();
}

bool is_helping_anyone( const Character *helper )
{
    if( helper == nullptr ) {
        return false;
    }
    return mp_help_pairs.find( helper->getID().get_value() ) != mp_help_pairs.end();
}

/// DDA MP v4.0a-177: session driving `who`, or -1 for the host avatar / none.
static int mp_session_sid_for( const Character *who )
{
    if( who == nullptr ) {
        return -1;
    }
    for( int sid : host_session_ids() ) {
        if( av_session_npc( sid ) == who ) {
            return sid;
        }
    }
    return -1;
}

static void mp_send_help_state( const Character *helper, bool on )
{
    const int sid = mp_session_sid_for( helper );
    if( sid >= 0 ) {
        netplay::host_send_event_to_sid( sid, on ? "on" : "off", netplay::EVENT_HELP );
    }
}

float help_speed_factor( const Character &target, const skill_id &skill )
{
    if( mp_help_pairs.empty() || skill.is_null() ) {
        return 1.0f;
    }
    float factor = 1.0f;
    for( const auto &entry : mp_help_pairs ) {
        if( entry.second != target.getID().get_value() ) {
            continue;
        }
        const Character *helper = mp_character_by_id( entry.first );
        if( helper == nullptr ) {
            continue;
        }
        const int level = helper->get_skill_level( skill );
        factor += 0.04f * static_cast<float>( level + 1 );
    }
    return std::min( factor, 1.6f );
}

/* Advance the assistance every world turn: drop pairs that walked away or
 * finished, push the butchering activity forward, and share the practice. */
static void host_pump_help()
{
    if( mp_help_pairs.empty() ) {
        return;
    }
    ++mp_help_tick;
    for( auto it = mp_help_pairs.begin(); it != mp_help_pairs.end(); ) {
        Character *helper = mp_character_by_id( it->first );
        Character *target = mp_character_by_id( it->second );
        const bool keep = helper != nullptr && target != nullptr &&
                          rl_dist( helper->pos_bub(), target->pos_bub() ) <= 1 &&
                          mp_helpable_activity( target->activity );
        if( !keep ) {
            if( helper != nullptr ) {
                helper->add_msg_if_player( m_info, fork_text( "You stop helping." ) );
            }
            if( target != nullptr && helper != nullptr ) {
                target->add_msg_if_player(
                    m_info, string_format( fork_text( "%s stops helping you." ),
                                           helper->get_name() ) );
            }
            // Clear the helper's top progress line and reset its "helping"
            // flag: the task ended, the pair walked apart, or the target died.
            const int helper_sid = mp_session_sid_for( helper );
            if( helper_sid >= 0 ) {
                netplay::host_send_hover_to_sid( helper_sid, "" );
                netplay::host_send_event_to_sid( helper_sid, "off", netplay::EVENT_HELP );
            } else if( helper != nullptr && helper->is_avatar() ) {
                mp_host_help_hint.clear();
            }
            it = mp_help_pairs.erase( it );
            continue;
        }
        const skill_id skill = mp_help_skill( target->activity );
        const int level = helper->get_skill_level( skill );
        const std::string id = target->activity.id().str();
        if( id == "ACT_BUTCHER" || id == "ACT_BUTCHER_FULL" ) {
            target->activity.moves_left = std::max( 0, target->activity.moves_left -
                                                    5 * ( level + 1 ) );
        }
        if( mp_diag_enabled() ) {
            if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "help: helper=%s target=%s act=%s level=%d moves_left=%d\n",
                              helper->get_name().c_str(), target->get_name().c_str(),
                              id.c_str(), level, target->activity.moves_left );
                std::fclose( f );
            }
        }
        if( mp_help_tick % 2 == 0 ) {
            target->practice( skill, 1 );
            helper->practice( skill, 1 );
        }
        // DDA MP v4.0a-175/180: show the progressing task at the top on the
        // helper's screen. A remote helper gets the hover line; when the host
        // itself helps, keep the line in host_help_hint() for its input loop.
        const std::string progress = mp_activity_progress( *target );
        const int helper_sid = mp_session_sid_for( helper );
        if( helper_sid >= 0 ) {
            netplay::host_send_hover_to_sid( helper_sid, progress );
        } else if( helper->is_avatar() ) {
            mp_host_help_hint = progress;
        }
        ++it;
    }
}

/* DDA MP v4.0a-174/178: bind a helper to a specific busy player. Shared by the
 * "help nearby" action and by the host-side player interaction menu, so the
 * host helps exactly the player it walked into. */
static void mp_register_help( Character &helper, Character &target )
{
    if( !mp_helpable_activity( target.activity ) ) {
        return;
    }
    mp_help_pairs[helper.getID().get_value()] = target.getID().get_value();
    mp_send_help_state( &helper, true );
    if( helper.is_avatar() ) {
        mp_host_help_hint = mp_activity_progress( target );
    }
    const std::string what = mp_help_activity_name( target.activity );
    if( netplay::mp_diag_enabled() ) {
        const skill_id diag_skill = mp_help_skill( target.activity );
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "help: registered helper=%s target=%s activity=%s skill=%s level=%d factor=%.2f\n",
                          helper.get_name().c_str(), target.get_name().c_str(), what.c_str(),
                          diag_skill.str().c_str(),
                          static_cast<int>( helper.get_skill_level( diag_skill ) ),
                          help_speed_factor( target, diag_skill ) );
            std::fclose( f );
        }
    }
    helper.add_msg_if_player( m_info, string_format( fork_text( "You help: %s." ), what ) );
    target.add_msg_if_player( m_info, string_format( fork_text( "%s helps you." ),
                             helper.get_name() ) );
}

bool host_help_nearby( Character &helper )
{
    if( !host_is_running() ) {
        return false;
    }
    const int helper_id = helper.getID().get_value();
    const auto existing = mp_help_pairs.find( helper_id );
    if( existing != mp_help_pairs.end() ) {
        Character *target = mp_character_by_id( existing->second );
        mp_help_pairs.erase( existing );
        const int helper_sid = mp_session_sid_for( &helper );
        mp_send_help_state( &helper, false );
        if( helper_sid >= 0 ) {
            netplay::host_send_hover_to_sid( helper_sid, "" );
        } else if( helper.is_avatar() ) {
            mp_host_help_hint.clear();
        }
        helper.add_msg_if_player( m_info, fork_text( "You stop helping." ) );
        if( target != nullptr ) {
            target->add_msg_if_player(
                m_info, string_format( fork_text( "%s stops helping you." ),
                                       helper.get_name() ) );
        }
        return true;
    }
    Character *best = nullptr;
    int best_dist = 99;
    const auto consider = [&]( Character & who ) {
        if( &who == &helper ) {
            return;
        }
        const int dist = rl_dist( who.pos_bub(), helper.pos_bub() );
        if( dist > 1 || dist >= best_dist || !mp_helpable_activity( who.activity ) ) {
            return;
        }
        best = &who;
        best_dist = dist;
    };
    consider( get_avatar() );
    for( int sid : host_session_ids() ) {
        npc *av = av_session_npc( sid );
        if( av != nullptr ) {
            consider( *av );
        }
    }
    if( best == nullptr ) {
        mp_send_help_state( &helper, false );
        helper.add_msg_if_player(
            m_info, fork_text( "There is no one nearby busy with a task you could help with." ) );
        return false;
    }
    mp_register_help( helper, *best );
    return true;
}

bool host_interact_player( npc &target )
{
    if( !host_is_running() || !mp_is_player_creature( &target ) ) {
        return false;
    }
    uilist menu;
    menu.text = string_format( fork_text( "Player: %s" ), target.get_name() );
    int help_idx = -1;
    if( mp_helpable_activity( target.activity ) ) {
        help_idx = 0;
        menu.addentry( string_format( fork_text( "Help: %s" ),
                                      fork_text( mp_help_activity_msgid( target.activity ).c_str() ) ) );
    }
    menu.addentry( fork_text( "Close" ) );
    if( netplay::mp_diag_enabled() ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "host interact open: %s activity=%s\n", target.get_name().c_str(),
                          mp_helpable_activity( target.activity )
                          ? mp_help_activity_msgid( target.activity ).c_str() : "" );
            std::fclose( f );
        }
    }
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    if( help_idx >= 0 && menu.ret == help_idx ) {
        Character &host_u = get_avatar();
        if( is_helping_anyone( &host_u ) ) {
            // Mirror the client menu: choosing Help while already helping
            // stops the current assistance after confirmation.
            if( query_yn( fork_text( "Stop helping?" ) ) ) {
                host_help_nearby( host_u );
            }
        } else {
            mp_register_help( host_u, target );
        }
    }
    return true;
}

static bool mp_dialogue_option_unsafe( const std::string &text )
{
    // Effects that open host-side UIs cannot be bridged yet. Filter the common
    // trade/training labels so choosing them cannot freeze the host in a menu.
    static const std::vector<std::string> bad = {
        _( "Trade" ), _( "Let's trade" ), _( "Train" ), _( "Training" ), _( "Bionics" )
    };
    for( const std::string &b : bad ) {
        if( !b.empty() && text.find( b ) != std::string::npos ) {
            return true;
        }
    }
    return false;
}

static void mp_end_dialogue( int sid, const std::string &why )
{
    mp_dialogues.erase( sid );
    if( !why.empty() ) {
        netplay::host_send_event_to_sid( sid, why, static_cast<int>( m_info ) );
    }
}

static void mp_send_dialogue_state( int sid )
{
    const auto it = mp_dialogues.find( sid );
    if( it == mp_dialogues.end() ) {
        return;
    }
    dialogue &d = *it->second;
    if( d.topic_stack.empty() ) {
        mp_end_dialogue( sid, fork_text( "Conversation ended." ) );
        return;
    }
    const talk_topic topic = d.topic_stack.back();
    std::string line = d.dynamic_line( topic );
    if( !line.empty() ) {
        if( line[0] != '*' && line[0] != '&' ) {
            line = string_format( "\"%s\"", line );
        }
        if( d.actor( true )->get_npc() ) {
            parse_tags( line, *d.actor( false )->get_character(),
                        *d.actor( true )->get_npc(), d, topic.item_type );
        } else {
            parse_tags( line, *d.actor( false )->get_character(),
                        *d.actor( false )->get_character(), d, topic.item_type );
        }
        line = uppercase_first_letter( line );
        if( line[0] == '&' ) {
            line = line.substr( 1 );
        } else if( line[0] == '*' ) {
            line = string_format( pgettext( "npc does something", "%s %s" ),
                                  d.actor( true )->disp_name(), line.substr( 1 ) );
        }
    }
    d.gen_responses( topic );
    std::string line_wire = line;
    std::string line_msgid;
    std::string line_instance;
    if( !line.empty() &&
        netplay::capture_msgid_for( line, line_msgid, line_instance ) ) {
        line_wire = "\x0a" + line_msgid + "\x0b" + line_instance;
    }
    std::string payload = line_wire;
    int shown = 0;
    for( size_t i = 0; i < d.responses.size(); i++ ) {
        if( d.response_condition_exists[i] && !d.response_condition_eval[i] ) {
            continue;
        }
        const talk_response &r = d.responses[i];
        // The engine's mission/trade/training effects act on the host avatar
        // (get_player_character()), not on the remote session avatar. Until a
        // transfer layer exists, only expose side-effect-free topic navigation.
        if( r.mission_selected != nullptr ||
            !r.skill.str().empty() || !r.style.str().empty() ||
            !r.dialogue_spell.str().empty() || !r.proficiency.str().empty() ||
            !r.success.effects.empty() || !r.failure.effects.empty() ) {
            continue;
        }
        const std::string &opt = r.text;
        if( opt.empty() || mp_dialogue_option_unsafe( opt ) ) {
            continue;
        }
        std::string opt_wire = opt;
        if( !r.truetext.empty() && opt == r.truetext.translated() ) {
            opt_wire = "\x05" + r.truetext.msgid();
        } else if( !r.falsetext.empty() && opt == r.falsetext.translated() ) {
            opt_wire = "\x05" + r.falsetext.msgid();
        }
        payload += '\x1f';
        payload += std::to_string( i );
        payload += '\x1e';
        payload += opt_wire;
        ++shown;
    }
    if( shown == 0 ) {
        payload += '\x1f';
        payload += "-1\x1e";
        payload += std::string( "\x05" ) + "Close";
    }
    netplay::host_send_event_to_sid( sid, payload, netplay::EVENT_DIALOGUE );
}

static void mp_start_dialogue( int sid, npc &av, npc &other )
{
    auto d = std::make_unique<dialogue>( get_talker_for( av ), get_talker_for( other ) );
    d->actor( true )->check_missions();
    for( mission *m : d->actor( true )->assigned_missions() ) {
        if( m->get_assigned_player_id() == av.getID() ) {
            d->missions_assigned.push_back( m );
        }
    }
    for( const std::string &topic_id : d->actor( true )->get_topics( false ) ) {
        d->add_topic( topic_id );
    }
    if( d->topic_stack.empty() ) {
        d->add_topic( "TALK_TALK" );
    }
    mp_dialogues[sid] = std::move( d );
    mp_send_dialogue_state( sid );
}

static std::string mp_mission_status_text( mission::mission_status st )
{
    // DDA MP v4.0a-202: return the untranslated msgid; the client translates it.
    switch( st ) {
        case mission::mission_status::success:
            return "Completed";
        case mission::mission_status::failure:
            return "Failed";
        case mission::mission_status::in_progress:
            return "In progress";
        default:
            return "Available";
    }
}

static void mp_send_mission_offers( int sid, npc &other )
{
    std::string payload;
    int total = 0;
    int shown = 0;
    for( size_t i = 0; i < other.chatbin.missions.size(); i++ ) {
        ++total;
        mission *m = other.chatbin.missions[i];
        if( m == nullptr || m->is_assigned() ) {
            continue;
        }
        if( !payload.empty() ) {
            payload += '\x1f';
        }
        payload += std::to_string( i );
        payload += '\x1e';
        payload += '\x07';
        payload += m->mission_id().str();
        ++shown;
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "missions offers sid=%d npc=%s total=%d shown=%d\n",
                      sid, other.get_name().c_str(), total, shown );
        std::fclose( f );
    }
    if( payload.empty() ) {
        netplay::host_send_event_to_sid( sid, fork_text( "No missions available." ),
                                         static_cast<int>( m_info ) );
    } else {
        netplay::host_send_event_to_sid( sid, payload, netplay::EVENT_MISSION_OFFERS );
    }
}

static void mp_send_mission_journal( int sid )
{
    std::string payload;
    npc *av = av_session_npc( sid );
    if( av == nullptr ) {
        netplay::host_send_event_to_sid( sid, fork_text( "No active missions." ),
                                         static_cast<int>( m_info ) );
        return;
    }
    for( mission *m : session_missions_for( *av ) ) {
        if( m == nullptr ) {
            continue;
        }
        if( !payload.empty() ) {
            payload += '\x1f';
        }
        std::string name_msgid = m->mission_id().str();
        std::string desc_msgid = m->mission_id().str();
        payload += '\x07';
        payload += name_msgid;
        payload += '\x1e';
        payload += '\x05';
        payload += mp_mission_status_text( m->get_status() );
        payload += '\x1e';
        payload += '\x08';
        payload += desc_msgid;
    }
    if( payload.empty() ) {
        netplay::host_send_event_to_sid( sid, fork_text( "No active missions." ),
                                         static_cast<int>( m_info ) );
    } else {
        netplay::host_send_event_to_sid( sid, payload, netplay::EVENT_MISSION_JOURNAL );
    }
}

/* DDA MP v4.0a-217: completion check used by the turn-in list and the turn-in
 * action. The engine decides normally; the test hook only unblocks the known
 * test-world missions whose headless avatar cannot satisfy the item scan. */
static bool mp_mission_ready_to_turn_in( mission *m, const npc &av, const npc &other )
{
    if( m == nullptr ) {
        return false;
    }
    if( m->is_complete( other.getID(), av ) ) {
        return true;
    }
    if( const char *force = std::getenv( "DDA_MP_TEST_MISSION_DONE" );
        force != nullptr && force[0] != '\0' ) {
        static const std::set<std::string> test_missions = {
            "MISSION_GET_INHALER", "MISSION_GET_ANTIBIOTICS"
        };
        if( test_missions.count( m->mission_id().str() ) > 0 ) {
            return true;
        }
    }
    return false;
}

static void mp_send_mission_turnins( int sid, npc &av, npc &other )
{
    // DDA MP v4.0a-217: accepted missions persist with the avatar, but the
    // per-session vector only knows what was accepted after the join. Merge
    // the avatar's active missions and the NPC's assigned list so a resumed
    // character can still turn missions in.
    std::vector<mission *> candidates;
    const auto add_candidate = [&]( mission * m ) {
        if( m != nullptr &&
            std::find( candidates.begin(), candidates.end(), m ) == candidates.end() ) {
            candidates.push_back( m );
        }
    };
    for( mission *m : session_missions_for( av ) ) {
        add_candidate( m );
    }
    for( mission *m : other.chatbin.missions_assigned ) {
        add_candidate( m );
    }
    // DDA MP test hook: "bring me item X" missions cannot be completed in the
    // test world, so put the required item into the avatar once.
    if( const char *test_done = std::getenv( "DDA_MP_TEST_MISSION_DONE" );
        test_done != nullptr && test_done[0] != '\0' ) {
        static std::map<int, bool> mp_test_mission_items;
        if( !mp_test_mission_items[sid] ) {
            mp_test_mission_items[sid] = true;
            for( mission *m : candidates ) {
                const mission_type &mt = m->get_type();
                const itype_id &iid = mt.item_id;
                if( !iid.str().empty() ) {
                    av.i_add( item( iid, calendar::turn ), true, nullptr, nullptr, true, false, true );
                } else if( !mt.group_id.str().empty() ) {
                    item grouped = item_group::item_from( mt.group_id, calendar::turn );
                    if( !grouped.is_null() ) {
                        av.i_add( grouped, true, nullptr, nullptr, true, false, true );
                    }
                } else {
                    // MGOAL_CONDITION missions carry no item id; the test world
                    // ones only need a single known item in the inventory.
                    static const std::map<std::string, std::string> goal_items = {
                        { "MISSION_GET_INHALER", "inhaler" },
                        { "MISSION_GET_ANTIBIOTICS", "antibiotics" },
                    };
                    const auto gi = goal_items.find( m->mission_id().str() );
                    if( gi != goal_items.end() ) {
                        item_location mission_item = av.i_add(
                                                          item( itype_id( gi->second ), calendar::turn ),
                                                          true, nullptr, nullptr, false, false, true );
                        if( netplay::mp_diag_enabled() ) {
                            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                                std::fprintf( f, "mission add sid=%d item=%s ok=%d where=%d\n",
                                              sid, gi->second.c_str(),
                                              mission_item ? 1 : 0,
                                              mission_item ? static_cast<int>( mission_item.where() ) : -1 );
                                std::fclose( f );
                            }
                        }
                    }
                }
                if( netplay::mp_diag_enabled() ) {
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f,
                                      "mission test sid=%d id=%s goal=%d item=%s "
                                      "group=%s count=%d inv=%d armed=%d "
                                      "has_inhaler=%d complete=%d\n",
                                      sid, m->mission_id().str().c_str(),
                                      static_cast<int>( mt.goal ), iid.str().c_str(),
                                      mt.group_id.str().c_str(), mt.item_count,
                                      static_cast<int>( av.inv_dump().size() ),
                                      av.is_armed() ? 1 : 0,
                                      av.has_amount( itype_id( "inhaler" ), 1 ) ? 1 : 0,
                                      m->is_complete( other.getID(), av ) ? 1 : 0 );
                        std::fclose( f );
                    }
                }
            }
        }
    }
    std::string payload;
    for( mission *m : candidates ) {
        if( m == nullptr || m->get_assigned_player_id() != av.getID() ||
            m->get_status() == mission::mission_status::success ) {
            continue;
        }
        const auto assigned = std::find( other.chatbin.missions_assigned.begin(),
                                         other.chatbin.missions_assigned.end(), m );
        if( assigned == other.chatbin.missions_assigned.end() ) {
            continue;
        }
        if( !mp_mission_ready_to_turn_in( m, av, other ) ) {
            continue;
        }
        if( !payload.empty() ) {
            payload += '\x1f';
        }
        payload += std::to_string( m->get_id() );
        payload += '\x1e';
        payload += '\x07';
        payload += m->mission_id().str();
    }
    if( payload.empty() ) {
        netplay::host_send_event_to_sid( sid, fork_text( "No missions to turn in." ),
                                         static_cast<int>( m_info ) );
    } else {
        netplay::host_send_event_to_sid( sid, payload, netplay::EVENT_MISSION_TURNIN );
    }
}

static void mp_send_trade_list( int sid, npc &av, npc &other, int mode )
{
    mp_trade_items[sid].clear();
    mp_trade_mode[sid] = mode;
    mp_trade_npc_id[sid] = other.getID().get_value();
    std::string payload = std::to_string( mode );
    payload += '\x1f';
    payload += std::to_string( mp_trade_credit[sid] );
    payload += '\x1f';
    payload += std::to_string( av.cash );
    payload += '\x1f';
    payload += std::to_string( other.cash );
    int shown = 0;
    const auto add = [&]( Character &carrier, item *it, int price ) {
        if( it == nullptr || shown >= 80 ) {
            return;
        }
        mp_trade_items[sid].push_back( { carrier.getID(),
                                         std::to_string( it->uid().get_value() ),
                                         price, it->count(), it->count_by_charges() } );
        payload += '\x1f';
        payload += std::to_string( shown );
        payload += '\x1e';
        payload += '\x06';
        payload += it->typeId().str();
        payload += '\x1e';
        payload += std::to_string( price );
        payload += '\x1e';
        payload += std::to_string( it->count() );
        payload += '\x1e';
        payload += it->count_by_charges() ? "1" : "0";
        ++shown;
    };
    if( mode == 0 ) {
        for( item *it : other.items_with( []( const item & i ) {
        return !i.made_of( phase_id::LIQUID );
        } ) ) {
            const int price = npc_trading::adjusted_price( it, it->count(), av, other );
            if( price >= 0 && other.wants_to_sell( item_location( other, it ), price ).success() ) {
                add( other, it, price );
            }
        }
    } else {
        for( item *it : av.inv_dump() ) {
            const int price = npc_trading::adjusted_price( it, it->count(), other, av );
            if( price >= 0 && other.wants_to_buy( *it, price ).success() ) {
                add( av, it, price );
            }
        }
    }
    if( shown == 0 ) {
        netplay::host_send_event_to_sid(
            sid, fork_text( mode == 0 ? "Nothing to buy." : "Nothing to sell." ),
            static_cast<int>( m_info ) );
        return;
    }
    netplay::host_send_event_to_sid( sid, payload, netplay::EVENT_TRADE_LIST );
}

static bool mp_take_item_part( Character &from, item_location loc,
                               int amount, item &out )
{
    item *it = loc.get_item();
    if( it == nullptr || amount < 1 ) {
        return false;
    }
    if( it->count_by_charges() ) {
        out = *it;
        if( amount >= it->charges ) {
            loc.remove_item();
        } else {
            out.charges = amount;
            it->charges -= amount;
        }
        return true;
    }
    if( amount != 1 ) {
        return false;
    }
    out = *it;
    loc.remove_item();
    return true;
}

/* DDA MP v4.0a-266: session handbrake. The stock handbrake() reads the host
 * avatar's position, so a remote driver pulling it did nothing. Same physics,
 * applied to the session avatar's vehicle, and the pull ends its turn. */
static void mp_session_handbrake( int sid, npc &av )
{
    map &here = get_map();
    const optional_vpart_position vp = here.veh_at( av.pos_bub() );
    if( !vp ) {
        return;
    }
    vehicle &veh = vp->vehicle();
    const int mp_vel_before = veh.velocity;
    const int mp_cruise_before = veh.cruise_velocity;
    netplay::host_send_event_to_sid( sid, _( "You pull a handbrake." ),
                                     static_cast<int>( m_info ) );
    veh.cruise_velocity = 0;
    if( veh.last_turn != 0_degrees && rng( 15, 60 ) * 100 < std::abs( veh.velocity ) ) {
        veh.skidding = true;
        netplay::host_send_event_fmt_to_sid( sid, "You lose control of %s.",
                                             { veh.name }, static_cast<int>( m_warning ) );
        veh.turn( veh.last_turn > 0_degrees ? 60_degrees : -60_degrees );
    } else {
        const int braking_power = std::abs( veh.velocity ) / 2 + 10 * 100;
        if( std::abs( veh.velocity ) < braking_power ) {
            veh.stop( here );
        } else {
            const int sgn = veh.velocity > 0 ? 1 : -1;
            veh.velocity = sgn * ( std::abs( veh.velocity ) - braking_power );
        }
    }
    av.set_moves( 0 );
    av_move_pool[sid] = 0;
    av_mark_acted( sid );
    mp_ctrl_log( string_format( "handbrake sid=%d vel=%d->%d cruise=%d->%d", sid,
                                mp_vel_before, veh.velocity, mp_cruise_before,
                                veh.cruise_velocity ) );
}

/* DDA MP v4.0a-282: actions whose callbacks only change the vehicle (or act on
 * the scoped session character without opening a host-side modal). Everything
 * else is streamed disabled so the client sees the full host menu and knows
 * why it cannot use that row yet. */
static bool mp_vehicle_menu_safe( const veh_menu_item &it )
{
    if( !it._hotkey_action.has_value() ) {
        return false;
    }
    static const std::set<std::string> safe_actions = {
        "TOGGLE_TRACKING", "HOTWIRE", "TOGGLE_ALARM",
        "RELEASE_CONTROLS", "TOGGLE_ENGINE", "PULL_HANDBRAKE",
        "SOUND_HORN", "DISCONNECT_CABLES", "LOCK_DOOR", "UNLOCK_DOOR",
        "TOGGLE_DOORS", "TOGGLE_CAMERA", "TOGGLE_REACTOR",
        "TOGGLE_HEADLIGHT", "TOGGLE_WIDE_HEADLIGHT",
        "TOGGLE_HALF_OVERHEAD_LIGHT", "TOGGLE_OVERHEAD_LIGHT",
        "TOGGLE_AISLE_LIGHT", "TOGGLE_DOME_LIGHT", "TOGGLE_ATOMIC_LIGHT",
        "TOGGLE_STEREO", "TOGGLE_CHIMES", "TOGGLE_FRIDGE",
        "TOGGLE_FREEZER", "TOGGLE_SPACE_HEATER", "TOGGLE_HEATED_TANK",
        "TOGGLE_COOLER", "TOGGLE_RECHARGER", "TOGGLE_PLOW",
        "TOGGLE_REAPER", "TOGGLE_PLANTER", "TOGGLE_SCOOP",
        "TOGGLE_WATER_PURIFIER", "TOGGLE_SMART_ENGINE_CONTROLLER",
        "TOGGLE_AUTOCLAVE", "TOGGLE_MWS",
        "TOGGLE_WASHING_MACHINE", "TOGGLE_DISHWASHER",
        "EXAMINE_VEHICLE_EFFECTS", "USE_NL_BOILER",
        // DDA MP v4.0a-315: EXAMINE_VEHICLE is now a client action (native
        // veh_interact on the mirror), so the host callback is not safe.
        "CONTROL_AUTOPILOT",
        "TURRET_TARGET_MODE", "TURRET_FIRE_MODE", "UNLOAD_TURRET",
        "FOLD_VEHICLE", "FAUCET_DRINK", "PURIFY_WATER",
        // DDA MP v4.0a-311: query_seed uilist + bridged query_int; the callback
        // uses the scoped session character.
        "USE_PLANTER",
    };
    return safe_actions.count( it._hotkey_action.value() ) > 0;
}

struct mp_vehicle_menu_data {
    bool ok = false;
    bool locked = false;
    uint32_t generation = 0;
    std::vector<veh_menu_item> items;
};

static int mp_vehicle_menu_key( const veh_menu_item &it )
{
    if( it._hotkey_action.has_value() && !it._hotkey_action->empty() ) {
        const std::vector<input_event> keys =
            input_context( "VEHICLE" ).keys_bound_to( *it._hotkey_action,
                    /* maximum_modifier_count = */ 1 );
        if( !keys.empty() ) {
            return keys.front().get_first_input();
        }
        return MENU_AUTOASSIGN;
    }
    if( it._hotkey_char.has_value() ) {
        return static_cast<unsigned char>( it._hotkey_char.value() );
    }
    return MENU_AUTOASSIGN;
}

static uint32_t mp_vehicle_menu_hash( const std::vector<veh_menu_item> &items )
{    uint32_t h = 2166136261u;
    const auto add = [&h]( const std::string & s ) {
        for( const unsigned char c : s ) {
            h ^= c;
            h *= 16777619u;
        }
        h ^= 0x1f;
        h *= 16777619u;
    };
    for( const veh_menu_item &it : items ) {
        add( it._text );
        add( it._desc );
        add( it._hotkey_action.value_or( "" ) );
        add( it._client_action.value_or( "" ) );
        add( it._hotkey_char.has_value() ? std::string( 1, it._hotkey_char.value() ) :
             std::string() );
        add( it._enabled ? "1" : "0" );
        add( it._check_locked ? "1" : "0" );
        add( it._check_theft ? "1" : "0" );
    }
    return h;
}

static bool mp_build_vehicle_menu( npc &av, mp_vehicle_menu_data &out,
                                   const tripoint_bub_ms &p )
{
    map &here = get_map();
    const optional_vpart_position vp = here.veh_at( p );
    if( !vp ) {
        return false;
    }
    veh_menu menu( vp->vehicle(), _( "Select an action" ) );
    try {
        mp_player_character_scope scope( av );
        vp->vehicle().build_interact_menu( menu, &here, p, false );
    } catch( ... ) {
        return false;
    }
    out.items = menu.get_items();
    out.locked = vp->vehicle().is_locked;
    out.generation = mp_vehicle_menu_hash( out.items );
    out.ok = true;
    return true;
}

static tripoint_bub_ms mp_vehicle_menu_target( int sid, npc &av )
{
    const auto it = av_vehicle_menu_off.find( sid );
    if( it == av_vehicle_menu_off.end() ) {
        return av.pos_bub();
    }
    return av.pos_bub() + tripoint_rel_ms( it->second.x, it->second.y, 0 );
}

static void mp_send_vehicle_menu_at( int sid, npc &av, const tripoint_bub_ms &p )
{
    mp_vehicle_menu_data built;
    if( !mp_build_vehicle_menu( av, built, p ) ) {
        netplay::host_send_event_to_sid( sid, netplay::fork_text( "You are not in a vehicle." ),
                                         static_cast<int>( m_info ) );
        return;
    }
    std::ostringstream os;
    JsonOut js( os );
    js.start_object();
    js.member( "generation", static_cast<int>( built.generation ) );
    js.member( "target_dx", p.x() - av.pos_bub().x() );
    js.member( "target_dy", p.y() - av.pos_bub().y() );
    js.member( "entries" );
    js.start_array();
    for( const veh_menu_item &it : built.items ) {
        const bool safe = mp_vehicle_menu_safe( it );
        const bool locked = it._check_locked && built.locked;
        std::string client_action = it._client_action.value_or( "" );
        if( client_action.empty() && it._hotkey_action.has_value() ) {
            if( it._hotkey_action.value() == "GET_ITEMS" ) {
                client_action = "items";
            } else if( it._hotkey_action.value() == "CONTROL_ENGINES" ) {
                client_action = "engines";
            } else if( it._hotkey_action.value() == "FAUCET_FILL" ) {
                client_action = "faucet_fill";
            } else if( it._hotkey_action.value() == "LOCKPICK" ) {
                client_action = "lockpick";
            } else if( it._hotkey_action.value() == "USE_WORKBENCH" ) {
                client_action = "workbench";
            } else if( it._hotkey_action.value() == "EXAMINE_VEHICLE" ) {
                client_action = "examine_vehicle";
            } else if( it._hotkey_action.value() == "CONTROL_AUTOPILOT" ) {
                client_action = "autopilot";
            }
        }
        const bool client_handled = !client_action.empty();
        const bool enabled = it._enabled && ( safe || client_handled ) && !locked;
        std::string desc = it._desc;
        if( !safe && !client_handled ) {
            if( !desc.empty() ) {
                desc += '\n';
            }
            desc += netplay::fork_text(
                        "Netplay: this action opens a host-side screen and is not available on the client yet." );
        }
        if( locked ) {
            if( !desc.empty() ) {
                desc += '\n';
            }
            desc += _( "Vehicle is locked." );
        }
        js.start_object();
        js.member( "text", it._text );
        js.member( "desc", desc );
        js.member( "enabled", enabled );
        js.member( "action", it._hotkey_action.value_or( "" ) );
        const int mp_key = mp_vehicle_menu_key( it );
        // DDA MP v4.0a-313: send the full input_event (type/sequence/mods),
        // not just the first input, so shifted/modified bindings survive.
        int mp_key_type = -1;
        std::string mp_key_seq;
        int mp_key_mods = 0;
        if( it._hotkey_action.has_value() && !it._hotkey_action->empty() ) {
            const std::vector<input_event> mp_keys =
                input_context( "VEHICLE" ).keys_bound_to( *it._hotkey_action,
                        /* maximum_modifier_count = */ 1 );
            if( !mp_keys.empty() ) {
                const input_event &mp_ev = mp_keys.front();
                mp_key_type = static_cast<int>( mp_ev.type );
                for( size_t si = 0; si < mp_ev.sequence.size(); ++si ) {
                    if( si > 0 ) {
                        mp_key_seq += ',';
                    }
                    mp_key_seq += std::to_string( mp_ev.sequence[si] );
                }
                for( const keymod_t m : mp_ev.modifiers ) {
                    if( m == keymod_t::ctrl ) {
                        mp_key_mods |= 1;
                    } else if( m == keymod_t::alt ) {
                        mp_key_mods |= 2;
                    } else if( m == keymod_t::shift ) {
                        mp_key_mods |= 4;
                    }
                }
            }
        }
        js.member( "key", mp_key );
        if( mp_key_type >= 0 ) {
            js.member( "key_type", mp_key_type );
            js.member( "key_seq", mp_key_seq );
            js.member( "key_mods", mp_key_mods );
        }
        if( client_handled ) {
            js.member( "client_action", client_action );
        }
        js.end_object();
    }
    js.end_array();
    js.end_object();
    netplay::host_send_event_to_sid( sid, os.str(), EVENT_VEHICLE_MENU );
}

static void mp_send_vehicle_menu( int sid, npc &av )
{
    mp_send_vehicle_menu_at( sid, av, mp_vehicle_menu_target( sid, av ) );
}

static void mp_execute_vehicle_menu( int sid, int generation, int index )
{
    npc *av = av_session_npc( sid );
    if( av == nullptr ) {
        return;
    }
    map &here = get_map();
    g->mp_anchor_map_on( *av, true );
    const tripoint_bub_ms mp_menu_pos = mp_vehicle_menu_target( sid, *av );
    mp_vehicle_menu_data built;
    if( !mp_build_vehicle_menu( *av, built, mp_menu_pos ) ) {
        netplay::host_send_event_to_sid( sid, netplay::fork_text( "You are not in a vehicle." ),
                                         static_cast<int>( m_info ) );
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
        return;
    }
    if( static_cast<uint32_t>( generation ) != built.generation ||
        index < 0 || index >= static_cast<int>( built.items.size() ) ) {
        // The menu changed while the client was looking at it; show the fresh
        // one instead of running a possibly different row.
        mp_send_vehicle_menu( sid, *av );
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
        return;
    }
    const veh_menu_item &chosen = built.items[index];
    const bool safe = mp_vehicle_menu_safe( chosen );
    const bool client_handled = chosen._client_action.has_value();
    const bool locked = chosen._check_locked && built.locked;
    if( ( !safe && !client_handled ) || !chosen._enabled || locked || !chosen._on_submit ) {
        netplay::host_send_event_to_sid(
            sid, netplay::fork_text( "That vehicle action is not available on the client." ),
            static_cast<int>( m_info ) );
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
        return;
    }
    const std::size_t msg_before = Messages::generation();
    const int moves_before = av->get_moves();
    const std::string mp_menu_action = chosen._hotkey_action.value_or( "" );
    mp_ctrl_log( string_format( "menu sid=%d gen=%u index=%d action=%s safe=%d enabled=%d",
                                sid, built.generation, index, mp_menu_action.c_str(),
                                safe ? 1 : 0, chosen._enabled ? 1 : 0 ) );
    try {
        mp_quiet_remote_data quiet;
        mp_player_character_scope scope( *av );
        chosen._on_submit();
    } catch( const std::exception &e ) {
        mp_ctrl_log( string_format( "vehicle menu action failed: %s", e.what() ) );
    } catch( ... ) {
        mp_ctrl_log( "vehicle menu action failed" );
    }
    if( std::getenv( "DDA_MP_TEST_HOTWIRE" ) != nullptr &&
        mp_menu_action == "HOTWIRE" && av->activity ) {
        // Test shortcut: skip the long hotwire activity and log the lock state.
        const bool mp_hot_locked_before = built.locked;
        av->set_moves( av->activity.moves_left + 100 );
        for( int guard = 0; guard < 10 && av->activity; ++guard ) {
            av->process_activity();
        }
        const optional_vpart_position mp_hot_vp = here.veh_at( av->pos_bub() );
        mp_ctrl_log( string_format(
                         "test hotwire sid=%d locked=%d->%d activity=%d cont=%d",
                         sid, mp_hot_locked_before ? 1 : 0,
                         mp_hot_vp ? ( mp_hot_vp->vehicle().is_locked ? 1 : 0 ) : -1,
                         av->activity ? 1 : 0,
                         av->controlling_vehicle ? 1 : 0 ) );
    }
    netplay::host_forward_new_messages( sid, msg_before );
    if( !g->swapping_dimensions ) {
        if( const optional_vpart_position vp = here.veh_at( mp_menu_pos ) ) {
            vp->vehicle().refresh();
        }
        here.invalidate_visibility_cache();
        here.invalidate_map_cache( here.get_abs_sub().z() );
    }
    const int moves_after = av->get_moves();
    if( moves_after < moves_before ) {
        av_move_pool[sid] = std::max( 0, moves_after );
        av->set_moves( av_move_pool[sid] );
        if( av_move_pool[sid] <= 0 ) {
            av_mark_acted( sid );
        }
    }
    int mp_veh_vel = 0;
    if( const optional_vpart_position vp = here.veh_at( mp_menu_pos ) ) {
        mp_veh_vel = vp->vehicle().velocity;
    }
    mp_ctrl_log( string_format( "menu done sid=%d action=%s vel=%d moves=%d->%d keep=%d",
                                sid, mp_menu_action.c_str(), mp_veh_vel, moves_before,
                                moves_after, chosen._keep_menu_open ? 1 : 0 ) );
    av_send_status( sid );
    av_send_session_picture( sid, av->pos_bub(), av );
    if( chosen._keep_menu_open && av->controlling_vehicle ) {
        mp_send_vehicle_menu( sid, *av );
    }
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
}

/* DDA MP v4.0a-287: engine configuration submenu. Mirrors
 * vehicle::control_engines()'s rows/part toggles, but the rows live on the
 * client and the host applies each toggle. */
struct mp_engine_row {
    int engine = -1;
    itype_id fuel;
    std::string text;
    bool enabled = false;
};

static bool mp_build_engine_rows( vehicle &veh, std::vector<mp_engine_row> &out )
{
    map &here = get_map();
    for( const int engine_idx : veh.engines ) {
        vehicle_part &vp = veh.part( engine_idx );
        if( !vp.info().engine_info.has_value() ) {
            continue;
        }
        for( const itype_id &fuel : vp.info().engine_info->fuel_opts ) {
            const bool active = vp.enabled && vp.fuel_current() == fuel;
            const bool has_fuel = veh.is_perpetual_type( vp ) ||
                                  veh.fuel_left( here, fuel ) > 0;
            mp_engine_row row;
            row.engine = engine_idx;
            row.fuel = fuel;
            row.text = string_format( "[%s] %s %s", active ? "x" : " ",
                                      vp.name(), fuel->nname( 1 ) );
            row.enabled = vp.is_available() && has_fuel;
            out.push_back( std::move( row ) );
        }
    }
    return !out.empty();
}

static uint32_t mp_engine_menu_hash( const std::vector<mp_engine_row> &rows )
{
    uint32_t h = 2166136261u;
    for( const mp_engine_row &r : rows ) {
        for( const unsigned char c : r.text ) {
            h ^= c;
            h *= 16777619u;
        }
        h ^= r.enabled ? '1' : '0';
        h *= 16777619u;
    }
    return h;
}

static void mp_send_engine_menu( int sid, npc &av )
{
    map &here = get_map();
    const optional_vpart_position vp = here.veh_at( av.pos_bub() );
    if( !vp ) {
        netplay::host_send_event_to_sid( sid, netplay::fork_text( "You are not in a vehicle." ),
                                         static_cast<int>( m_info ) );
        return;
    }
    std::vector<mp_engine_row> rows;
    if( !mp_build_engine_rows( vp->vehicle(), rows ) ) {
        netplay::host_send_event_to_sid( sid, netplay::fork_text( "This vehicle has no engines." ),
                                         static_cast<int>( m_info ) );
        return;
    }
    const uint32_t generation = mp_engine_menu_hash( rows );
    std::ostringstream os;
    JsonOut js( os );
    js.start_object();
    js.member( "generation", static_cast<int>( generation ) );
    js.member( "rows" );
    js.start_array();
    for( const mp_engine_row &r : rows ) {
        js.start_object();
        js.member( "text", r.text );
        js.member( "enabled", r.enabled );
        js.end_object();
    }
    js.end_array();
    js.end_object();
    netplay::host_send_event_to_sid( sid, os.str(), EVENT_VEHICLE_ENGINE_MENU );
}

static void mp_toggle_engine( int sid, int generation, int index )
{
    npc *av = av_session_npc( sid );
    if( av == nullptr ) {
        return;
    }
    map &here = get_map();
    g->mp_anchor_map_on( *av, true );
    const optional_vpart_position vp = here.veh_at( av->pos_bub() );
    if( !vp ) {
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
        return;
    }
    vehicle &veh = vp->vehicle();
    std::vector<mp_engine_row> rows;
    if( !mp_build_engine_rows( veh, rows ) ||
        static_cast<uint32_t>( generation ) != mp_engine_menu_hash( rows ) ||
        index < 0 || index >= static_cast<int>( rows.size() ) ) {
        mp_send_engine_menu( sid, *av );
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
        return;
    }
    const mp_engine_row &row = rows[index];
    vehicle_part &part = veh.part( row.engine );
    if( part.fuel_current() == row.fuel ) {
        part.enabled = !part.enabled;
    } else {
        part.fuel_set( row.fuel );
    }
    const std::size_t msg_before = Messages::generation();
    const bool engines_were_on = veh.engine_on;
    for( const int p : veh.engines ) {
        veh.engine_on = veh.engine_on || veh.part( p ).enabled;
    }
    const int safe_vel = veh.safe_velocity( here );
    if( veh.velocity > safe_vel ) {
        veh.cruise_velocity = safe_vel;
    }
    if( engines_were_on && !veh.engine_on ) {
        add_msg( _( "You turn off the %s's engines to change their configurations." ),
                 veh.name );
    } else if( !av->controlling_vehicle ) {
        add_msg( _( "You change the %s's engine configuration." ), veh.name );
    }
    if( veh.engine_on ) {
        veh.start_engines( here, av );
    }
    veh.refresh();
    netplay::host_forward_new_messages( sid, msg_before );
    mp_ctrl_log( string_format( "engine toggle sid=%d gen=%u index=%d engine=%d fuel=%s on=%d",
                                sid, static_cast<uint32_t>( generation ), index,
                                row.engine, row.fuel.str(), veh.engine_on ? 1 : 0 ) );
    av_send_status( sid );
    av_send_session_picture( sid, av->pos_bub(), av );
    mp_send_engine_menu( sid, *av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
}

/* DDA MP v4.0a-201: refuel a vehicle from the session avatar's inventory.
 * Mirrors veh_interact::do_refill: pick the first refillable part with a
 * compatible item and let the engine's vehicle activity do the transfer. */
static void mp_vehicle_refuel( int sid, npc &av, int want_part = -1,
                               const std::string &refill_uid = std::string() )
{
    map &here = get_map();
    const optional_vpart_position vp = here.veh_at( av.pos_bub() );
    if( !vp ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "vehicle refuel sid=%d result=no_vehicle\n", sid );
            std::fclose( f );
        }
        netplay::host_send_event_to_sid(
            sid, fork_text( "You are not in a vehicle." ), static_cast<int>( m_info ) );
        return;
    }
    vehicle &veh = vp->vehicle();
    if( veh.velocity != 0 ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "vehicle refuel sid=%d result=moving velocity=%d\n",
                          sid, veh.velocity );
            std::fclose( f );
        }
        netplay::host_send_event_to_sid(
            sid, fork_text( "You can't refuel a moving vehicle." ), static_cast<int>( m_info ) );
        return;
    }

    auto part_accepts = []( vehicle_part &pt, const item &it ) {
        if( !pt.is_available() ) {
            return false;
        }
        const bool tank = pt.is_tank();
        if( !tank && !pt.is_fuel_store() ) {
            return false;
        }
        if( tank ) {
            return it.is_watertight_container() && it.num_item_stacks() == 1 &&
                   pt.can_reload( it.only_item() );
        }
        return pt.can_reload( it ) || pt.get_base().can_reload_with( it, true );
    };

    int part_idx = -1;
    item_location refill;
    if( !refill_uid.empty() ) {
        // DDA MP v4.0a-307: the native client picked the part and the exact
        // fuel item; validate that pair instead of guessing.
        refill = av_find_by_uid( av, refill_uid );
        if( !refill ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "vehicle refuel sid=%d result=item_moved uid=%s\n",
                              sid, refill_uid.c_str() );
                std::fclose( f );
            }
            netplay::host_send_event_to_sid(
                sid, fork_text( "That item moved." ), static_cast<int>( m_info ) );
            return;
        }
        if( want_part >= 0 && want_part < veh.part_count() &&
            part_accepts( veh.part( want_part ), *refill ) ) {
            part_idx = want_part;
        } else {
            for( int i = 0; i < veh.part_count() && part_idx < 0; ++i ) {
                if( part_accepts( veh.part( i ), *refill ) ) {
                    part_idx = i;
                }
            }
        }
        if( part_idx < 0 ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f,
                              "vehicle refuel sid=%d result=part_not_compatible part=%d uid=%s\n",
                              sid, want_part, refill_uid.c_str() );
                std::fclose( f );
            }
            netplay::host_send_event_to_sid(
                sid, fork_text( "You can't refuel that part with this item." ),
                static_cast<int>( m_info ) );
            return;
        }
    } else {
        for( int i = 0; i < veh.part_count() && part_idx < 0; ++i ) {
            vehicle_part &pt = veh.part( i );
            if( !pt.is_available() ) {
                continue;
            }
            const bool tank = pt.is_tank();
            if( !tank && !pt.is_fuel_store() ) {
                continue;
            }
            for( item *it : av.items_with( []( const item & ) {
            return true;
            } ) ) {
                if( it == nullptr ) {
                    continue;
                }
                if( part_accepts( pt, *it ) ) {
                    part_idx = i;
                    refill = item_location( av, it );
                    break;
                }
            }
        }
    }
    if( part_idx < 0 ) {
        int tanks = 0;
        int stores = 0;
        for( int i = 0; i < veh.part_count(); ++i ) {
            const vehicle_part &pt = veh.part( i );
            if( pt.is_tank() ) {
                ++tanks;
            }
            if( pt.is_fuel_store() ) {
                ++stores;
            }
        }
        int gas = 0;
        for( item *it : av.items_with( []( const item & ) {
        return true;
        } ) ) {
            if( it != nullptr && it->typeId() == itype_id( "gasoline" ) ) {
                ++gas;
            }
        }
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "vehicle refuel sid=%d result=no_fuel parts=%d tanks=%d stores=%d gas=%d\n",
                          sid, veh.part_count(), tanks, stores, gas );
            std::fclose( f );
        }
        netplay::host_send_event_to_sid(
            sid, fork_text( "You have no fuel for this vehicle." ),
            static_cast<int>( m_info ) );
        return;
    }
    vehicle_part &pt = veh.part( part_idx );
    const point_rel_ms q = veh.coord_translate( pt.mount );
    const int idx = veh.index_of_part( &pt );
    const int64_t fuel_before = veh.fuel_left( here, itype_id( "gasoline" ) );
    av.set_moves( 100 );
    av.assign_activity( vehicle_activity_actor(
                            VEHICLE_REFILL, 0_seconds, &veh, veh.pos_abs() + q,
                            tripoint_rel_ms( pt.mount, 0 ), idx, pt.info().id, refill ) );
    // The refill activity has no duration; finish it right away so the client
    // sees the result without waiting for the next turn boundary.
    static const activity_id mp_act_vehicle( "ACT_VEHICLE" );
    for( int guard = 0; guard < 10 && av.activity && av.activity.id() == mp_act_vehicle;
         ++guard ) {
        av.process_activity();
    }
    av.set_moves( 0 );
    const int64_t fuel_after = veh.fuel_left( here, itype_id( "gasoline" ) );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "vehicle refuel sid=%d part=%d index=%d before=%lld after=%lld activity=%d\n",
                      sid, part_idx, idx, static_cast<long long>( fuel_before ),
                      static_cast<long long>( fuel_after ), av.activity ? 1 : 0 );
        std::fclose( f );
    }
}

/* DDA MP test hook: put a pristine car under the session avatar and give it a
 * gasoline item, so the refuel activity can be exercised without a real save. */
static tripoint_bub_ms mp_test_pet_horse_pos;
static bool mp_test_pet_ready = false;
static tripoint_bub_ms mp_test_npc_pos;
static tripoint_bub_ms mp_test_npc_avatar_pos;
static bool mp_test_npc_ready = false;
static tripoint_bub_ms mp_test_computer_pos;
static bool mp_test_computer_ready = false;
static void mp_test_spawn_car( npc &av, bool damaged = false )
{
    map &here = get_map();
    if( here.veh_at( av.pos_bub() ) ) {
        return;
    }
    const bool mp_workbench_test = std::getenv( "DDA_MP_TEST_WORKBENCH" ) != nullptr;
    const bool mp_veh_tool_test = std::getenv( "DDA_MP_TEST_VEH_TOOL" ) != nullptr;
    const bool mp_smart_test = std::getenv( "DDA_MP_TEST_SMART_ENGINE" ) != nullptr;
    const bool mp_turret_auto_test = std::getenv( "DDA_MP_TEST_TURRET_AUTO" ) != nullptr;
    const bool mp_turret_aim_test = std::getenv( "DDA_MP_TEST_TURRET_AIM" ) != nullptr ||
                                    mp_turret_auto_test;
    const bool mp_turret_test = std::getenv( "DDA_MP_TEST_TURRET" ) != nullptr ||
                                mp_turret_aim_test;
    const bool mp_eoc_test = std::getenv( "DDA_MP_TEST_EOC" ) != nullptr;
    const bool mp_utility_test = std::getenv( "DDA_MP_TEST_UTILITY" ) != nullptr;
    const bool mp_cart_test = mp_workbench_test || mp_veh_tool_test;
    const bool mp_drag_test = std::getenv( "DDA_MP_TEST_VEHICLE_DRAG" ) != nullptr;
    static const point offsets[] = {
        { 2, 0 }, { 0, 2 }, { -2, 0 }, { 0, -2 }, { 3, 0 }, { 0, 3 }
    };
    vehicle *veh = nullptr;
    tripoint_bub_ms spawn = av.pos_bub();
    for( const point &off : offsets ) {
        const tripoint_bub_ms p = av.pos_bub() + tripoint_rel_ms( off.x, off.y, 0 );
        if( !here.inbounds( p ) || here.veh_at( p ) ) {
            continue;
        }
        veh = here.add_vehicle( vproto_id( mp_drag_test ? "bicycle" :
                                           mp_utility_test ? "mp_utility_cart" :
                                           mp_cart_test ? "golf_cart" : "car" ),
                                p, 0_degrees,
                                0, damaged ? veh_spawn_status::DEFAULT_LIGHT_DMG
                                : veh_spawn_status::PRISTINE, false, true );
        if( veh != nullptr ) {
            spawn = p;
            break;
        }
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "test spawn car pos=%d,%d result=%d damaged=%d\n",
                      spawn.x(), spawn.y(), veh != nullptr ? 1 : 0, damaged ? 1 : 0 );
        std::fclose( f );
    }
    if( veh != nullptr ) {
        av.setpos( here, spawn, false );
        if( mp_cart_test ) {
            // Free a center mount by removing its seat, install the test
            // station there and keep the avatar on the vehicle origin so the
            // vehicle JSON mirror is streamed.
            for( int i = 0; i < veh->part_count(); ++i ) {
                vehicle_part &pt = veh->part( i );
                if( pt.is_battery() ) {
                    pt.ammo_set( itype_id( "battery" ), 1000 );
                }
            }
            const vpart_id mp_station_id( mp_workbench_test ? "workbench" : "mp_tool_station" );
            const vpart_info &mp_station_info = mp_station_id.obj();
            int station_idx = -1;
            point_rel_ms station_mount( 0, 0 );
            for( const point &off : { point( 0, 1 ), point( 0, 0 ) } ) {
                const point_rel_ms mount( off.x, off.y );
                for( int i = veh->part_count() - 1; i >= 0; --i ) {
                    vehicle_part &pt = veh->part( i );
                    if( pt.mount == mount && pt.is_seat() ) {
                        veh->remove_part( pt );
                    }
                }
                veh->part_removal_cleanup( here );
                if( veh->can_mount( mount, mp_station_info ).success() ) {
                    station_idx = veh->install_part( here, mount, mp_station_id );
                    if( station_idx >= 0 ) {
                        station_mount = mount;
                        break;
                    }
                }
            }
            if( station_idx >= 0 ) {
                if( mp_veh_tool_test ) {
                    item test_tool( itype_id( "mp_test_tool" ) );
                    if( std::getenv( "DDA_MP_TEST_TOOL_ATTACH" ) != nullptr ) {
                        // Leave the station empty and put the tool in the
                        // avatar inventory so the attach row is enabled.
                        auto count_items = []( const npc & who ) {
                            int n = 0;
                            who.visit_items( [&]( const item_location &cand ) {
                                if( cand ) {
                                    ++n;
                                }
                                return VisitResponse::NEXT;
                            } );
                            return n;
                        };
                        const int inv_before = count_items( av );
                        av.i_add( test_tool );
                        mp_tag_character_items( av );
                        bool tool_found = false;
                        std::string tool_uid;
                        av.visit_items( [&]( const item_location &cand ) {
                            if( cand && cand->typeId() == itype_id( "mp_test_tool" ) ) {
                                tool_found = true;
                                tool_uid = cand->get_var( "mp_uid", std::string() );
                            }
                            return VisitResponse::NEXT;
                        } );
                        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                            std::fprintf( f,
                                          "test tool attach fixture items=%d->%d found=%d uid=%s\n",
                                          inv_before, count_items( av ), tool_found ? 1 : 0,
                                          tool_uid.c_str() );
                            std::fclose( f );
                        }
                    } else {
                        test_tool.invlet = 'T';
                        veh->attach_tool( station_idx, test_tool );
                    }
                }
                // Keep the avatar on the vehicle origin (the mirror is
                // streamed for the vehicle under it); the station is the
                // adjacent tile the client examine prefers.
                av.setpos( here, veh->bub_part_pos( here, veh->part( 0 ) ), false );
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f,
                                  "test station part=%d mount=%d,%d tool=%s attach=%d\n",
                                  station_idx, station_mount.x(), station_mount.y(),
                                  mp_veh_tool_test ? "mp_test_tool" : "workbench",
                                  std::getenv( "DDA_MP_TEST_TOOL_ATTACH" ) != nullptr ? 1 : 0 );
                    std::fclose( f );
                }
            }
        }
        if( mp_smart_test ) {
            // Smart controller test: normal car (controls+dashboard at the
            // origin), install the controller there and stand on controls.
            for( int i = 0; i < veh->part_count(); ++i ) {
                if( veh->part( i ).is_battery() ) {
                    veh->part( i ).ammo_set( itype_id( "battery" ), 1000 );
                }
            }
            point_rel_ms smart_mount( 0, 0 );
            tripoint_bub_ms ctrl_pos = veh->bub_part_pos( here, veh->part( 0 ) );
            for( int i = 0; i < veh->part_count(); ++i ) {
                const vehicle_part &pt = veh->part( i );
                if( pt.info().has_flag( "CONTROLS" ) ) {
                    smart_mount = pt.mount;
                    ctrl_pos = veh->bub_part_pos( here, pt );
                    break;
                }
            }
            int smart_idx = -1;
            const vpart_info &smart_info = vpart_id( "smart_engine_controller" ).obj();
            for( const point &off : { point( 0, 0 ), point( 0, 1 ), point( 0, -1 ) } ) {
                const point_rel_ms mount( smart_mount.x() + off.x, smart_mount.y() + off.y );
                if( veh->can_mount( mount, smart_info ).success() ) {
                    smart_idx = veh->install_part( here, mount,
                                                   vpart_id( "smart_engine_controller" ) );
                    if( smart_idx >= 0 ) {
                        break;
                    }
                }
            }
            if( smart_idx >= 0 ) {
                av.setpos( here, ctrl_pos, false );
            }
            if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                std::fprintf( f, "test smart engine part=%d pos=%d,%d\n",
                              smart_idx, ctrl_pos.x(), ctrl_pos.y() );
                std::fclose( f );
            }
        }
        if( mp_turret_test ) {
            // Turret reload test: normal car, turret on the controls tile and
            // a loaded STANAG magazine in the avatar's backpack.
            for( int i = 0; i < veh->part_count(); ++i ) {
                vehicle_part &pt = veh->part( i );
                if( pt.is_battery() ) {
                    pt.ammo_set( itype_id( "battery" ), 1000 );
                } else if( pt.is_tank() && pt.get_base().empty() ) {
                    pt.ammo_set( itype_id( "gasoline" ), 200 );
                }
            }
            point_rel_ms turret_mount( 0, 0 );
            tripoint_bub_ms ctrl_pos = veh->bub_part_pos( here, veh->part( 0 ) );
            for( int i = 0; i < veh->part_count(); ++i ) {
                const vehicle_part &pt = veh->part( i );
                if( pt.info().has_flag( "CONTROLS" ) ) {
                    turret_mount = pt.mount;
                    ctrl_pos = veh->bub_part_pos( here, pt );
                    break;
                }
            }
            int turret_idx = -1;
            const vpart_info &turret_mount_info = vpart_id( "turret_mount" ).obj();
            const vpart_info &turret_info = vpart_id( "turret_m249" ).obj();
            for( const point &off : { point( 0, 0 ), point( 0, 1 ), point( 0, -1 ),
                                      point( -1, 0 ), point( 1, 0 ) } ) {
                const point_rel_ms mount( turret_mount.x() + off.x, turret_mount.y() + off.y );
                const ret_val<void> mount_res = veh->can_mount( mount, turret_mount_info );
                if( !mount_res.success() ) {
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                        std::fprintf( f, "test turret mount %d,%d fail=%s\n",
                                      mount.x(), mount.y(), mount_res.c_str() );
                        std::fclose( f );
                    }
                    continue;
                }
                const int mount_idx = veh->install_part( here, mount, vpart_id( "turret_mount" ) );
                if( mount_idx < 0 ) {
                    continue;
                }
                const ret_val<void> turret_res = veh->can_mount( mount, turret_info );
                if( !turret_res.success() ) {
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                        std::fprintf( f, "test turret part %d,%d fail=%s\n",
                                      mount.x(), mount.y(), turret_res.c_str() );
                        std::fclose( f );
                    }
                    continue;
                }
                turret_idx = veh->install_part( here, mount, vpart_id( "turret_m249" ) );
                if( turret_idx >= 0 ) {
                    if( mp_turret_auto_test ) {
                        const vpart_info &controls_info = vpart_id( "controls_turret" ).obj();
                        if( veh->can_mount( mount, controls_info ).success() ) {
                            veh->install_part( here, mount, vpart_id( "controls_turret" ) );
                        }
                    }
                    break;
                }
            }
            if( turret_idx >= 0 ) {
                if( mp_turret_auto_test ) {
                    veh->part( turret_idx ).enabled = true;
                }
                if( mp_turret_aim_test ) {
                    turret_data loaded = veh->turret_query( veh->part( turret_idx ) );
                    if( loaded ) {
                        item magazine( itype_id( "stanag10" ) );
                        magazine.ammo_set( itype_id( "556" ), 10 );
                        loaded.base()->put_in( magazine, pocket_type::MAGAZINE_WELL );
                    }
                }
                av.setpos( here, ctrl_pos, false );
            }
            if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                std::fprintf( f, "test turret part=%d pos=%d,%d auto=%d enabled=%d\n",
                              turret_idx, ctrl_pos.x(), ctrl_pos.y(),
                              mp_turret_auto_test ? 1 : 0,
                              turret_idx >= 0 && veh->part( turret_idx ).enabled ? 1 : 0 );
                std::fclose( f );
            }
        }
        if( mp_eoc_test ) {
            // EOC test: module on the controls tile so the control menu shows
            // the "Activate" row.
            for( int i = 0; i < veh->part_count(); ++i ) {
                vehicle_part &pt = veh->part( i );
                if( pt.is_battery() ) {
                    pt.ammo_set( itype_id( "battery" ), 1000 );
                } else if( pt.is_tank() && pt.get_base().empty() ) {
                    pt.ammo_set( itype_id( "gasoline" ), 200 );
                }
            }
            point_rel_ms eoc_mount( 0, 0 );
            tripoint_bub_ms ctrl_pos = veh->bub_part_pos( here, veh->part( 0 ) );
            for( int i = 0; i < veh->part_count(); ++i ) {
                const vehicle_part &pt = veh->part( i );
                if( pt.info().has_flag( "CONTROLS" ) ) {
                    eoc_mount = pt.mount;
                    ctrl_pos = veh->bub_part_pos( here, pt );
                    break;
                }
            }
            int eoc_idx = -1;
            const vpart_info &eoc_info = vpart_id( "mp_eoc_part" ).obj();
            for( const point &off : { point( 0, 0 ), point( 0, 1 ), point( 0, -1 ),
                                      point( -1, 0 ), point( 1, 0 ) } ) {
                const point_rel_ms mount( eoc_mount.x() + off.x, eoc_mount.y() + off.y );
                if( veh->can_mount( mount, eoc_info ).success() ) {
                    eoc_idx = veh->install_part( here, mount, vpart_id( "mp_eoc_part" ) );
                    if( eoc_idx >= 0 ) {
                        break;
                    }
                }
            }
            if( eoc_idx >= 0 ) {
                av.setpos( here, ctrl_pos, false );
            }
            if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                std::fprintf( f, "test eoc part=%d pos=%d,%d\n",
                              eoc_idx, ctrl_pos.x(), ctrl_pos.y() );
                std::fclose( f );
            }
        }
        if( mp_utility_test ) {
            // Washer/dishwasher runtime test vehicle: water tank, battery,
            // filthy cargo and detergent.
            tripoint_bub_ms ctrl_pos = veh->bub_part_pos( here, veh->part( 0 ) );
            point_rel_ms ctrl_mount( 0, 0 );
            for( int i = 0; i < veh->part_count(); ++i ) {
                vehicle_part &pt = veh->part( i );
                if( pt.info().has_flag( "CONTROLS" ) ) {
                    ctrl_pos = veh->bub_part_pos( here, pt );
                    ctrl_mount = pt.mount;
                } else if( pt.is_battery() ) {
                    pt.ammo_set( itype_id( "battery" ), 5000 );
                } else if( pt.is_tank() ) {
                    pt.ammo_set( itype_water_clean, 200 );
                } else if( pt.info().has_flag( "WASHING_MACHINE" ) ) {
                    item clothes( itype_id( "backpack" ) );
                    clothes.set_flag( flag_FILTHY );
                    veh->get_items( pt ).insert( here, clothes );
                } else if( pt.info().has_flag( "DISHWASHER" ) ) {
                    item dish( itype_id( "screwdriver" ) );
                    dish.set_flag( flag_FILTHY );
                    veh->get_items( pt ).insert( here, dish );
                }
            }
            for( int i = 0; i < 5; ++i ) {
                item detergent_item( itype_id( "detergent" ) );
                av.i_add_or_drop( detergent_item );
            }
            item seeds( itype_id( "seed_wheat" ) );
            av.i_add_or_drop( seeds );
            int seed_part = -1;
            const vpart_info &seed_info = vpart_id( "seed_drill" ).obj();
            for( const point &off : { point( 1, 0 ), point( 1, 1 ), point( 0, 2 ),
                                      point( 1, 2 ), point( -2, 0 ), point( -2, 1 ),
                                      point( -1, 2 ) } ) {
                const point_rel_ms mount( ctrl_mount.x() + off.x, ctrl_mount.y() + off.y );
                if( veh->can_mount( mount, seed_info ).success() ) {
                    seed_part = veh->install_part( here, mount, vpart_id( "seed_drill" ) );
                    if( seed_part >= 0 ) {
                        // Normal installs go through the activity actor, which
                        // refreshes the map's vehicle cache; the direct test
                        // install must do it too or veh_at misses the new tile.
                        here.add_vehicle_to_cache( veh );
                        break;
                    }
                }
            }
            av.setpos( here, ctrl_pos, false );
            if( std::getenv( "DDA_MP_TEST_TIEDOWN" ) != nullptr ) {
                // Tiedown test: a cargo_space next to the controls and a
                // movable bench on a free adjacent tile.
                const vpart_info &cargo_info = vpart_id( "cargo_space" ).obj();
                const point_rel_ms cargo_mount( ctrl_mount.x(), ctrl_mount.y() - 1 );
                if( veh->can_mount( cargo_mount, vpart_id( "frame" ).obj() ).success() ) {
                    veh->install_part( here, cargo_mount, vpart_id( "frame" ) );
                }
                const int cargo_part = veh->can_mount( cargo_mount, cargo_info ).success() ?
                                       veh->install_part( here, cargo_mount,
                                                          vpart_id( "cargo_space" ) ) : -1;
                if( cargo_part >= 0 ) {
                    here.add_vehicle_to_cache( veh );
                }
                const tripoint_bub_ms furn_pos( ctrl_pos.x() + 1, ctrl_pos.y() + 1,
                                                ctrl_pos.z() );
                const bool furn_ok = here.inbounds( furn_pos ) &&
                                     !here.veh_at( furn_pos ) && !here.has_furn( furn_pos );
                if( furn_ok ) {
                    here.furn_set( furn_pos, furn_str_id( "f_bench" ) );
                }
                av.set_str_base( 20 );
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f, "test tiedown cargo=%d mount=%d,%d furn=%d pos=%d,%d\n",
                                  cargo_part, cargo_mount.x(), cargo_mount.y(),
                                  furn_ok ? 1 : 0, furn_pos.x(), furn_pos.y() );
                    std::fclose( f );
                }
            }
            if( std::getenv( "DDA_MP_TEST_HARNESS" ) != nullptr ) {
                // Harness test: a yoke next to the controls and a friendly
                // mountable horse on a free adjacent tile.
                const vpart_info &yoke_info = vpart_id( "yoke_harness" ).obj();
                const point_rel_ms yoke_mount( ctrl_mount.x(), ctrl_mount.y() - 1 );
                const int yoke_part = veh->can_mount( yoke_mount, yoke_info ).success() ?
                                      veh->install_part( here, yoke_mount,
                                                         vpart_id( "yoke_harness" ) ) : -1;
                if( yoke_part >= 0 ) {
                    here.add_vehicle_to_cache( veh );
                }
                const tripoint_bub_ms mon_pos( ctrl_pos.x() + 1, ctrl_pos.y() + 1,
                                               ctrl_pos.z() );
                monster *horse = nullptr;
                if( here.inbounds( mon_pos ) && !here.veh_at( mon_pos ) &&
                    !here.has_furn( mon_pos ) && g->is_empty( mon_pos ) ) {
                    horse = g->place_critter_at( mtype_id( "mon_horse" ), mon_pos );
                    if( horse != nullptr ) {
                        horse->friendly = 1;
                    }
                }
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f, "test harness yoke=%d mount=%d,%d horse=%d pos=%d,%d\n",
                                  yoke_part, yoke_mount.x(), yoke_mount.y(),
                                  horse != nullptr ? 1 : 0, mon_pos.x(), mon_pos.y() );
                    std::fclose( f );
                }
            }
            if( std::getenv( "DDA_MP_TEST_CAPTURE" ) != nullptr ) {
                // Capture test: a livestock stall next to the controls and a
                // monster on a free adjacent tile.
                const vpart_info &stall_info = vpart_id( "livestock_stall" ).obj();
                const point_rel_ms stall_mount( ctrl_mount.x(), ctrl_mount.y() - 1 );
                if( veh->can_mount( stall_mount, vpart_id( "frame" ).obj() ).success() ) {
                    veh->install_part( here, stall_mount, vpart_id( "frame" ) );
                }
                const int stall_part = veh->can_mount( stall_mount, stall_info ).success() ?
                                       veh->install_part( here, stall_mount,
                                                          vpart_id( "livestock_stall" ) ) : -1;
                if( stall_part >= 0 ) {
                    here.add_vehicle_to_cache( veh );
                }
                const tripoint_bub_ms mon_pos( ctrl_pos.x() + 1, ctrl_pos.y() + 1,
                                               ctrl_pos.z() );
                monster *animal = nullptr;
                if( here.inbounds( mon_pos ) && !here.veh_at( mon_pos ) &&
                    !here.has_furn( mon_pos ) && g->is_empty( mon_pos ) ) {
                    animal = g->place_critter_at( mtype_id( "mon_horse" ), mon_pos );
                    if( animal != nullptr ) {
                        animal->friendly = 1;
                    }
                }
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f, "test capture stall=%d mount=%d,%d animal=%d pos=%d,%d\n",
                                  stall_part, stall_mount.x(), stall_mount.y(),
                                  animal != nullptr ? 1 : 0, mon_pos.x(), mon_pos.y() );
                    std::fclose( f );
                }
            }
            if( std::getenv( "DDA_MP_TEST_BIKERACK" ) != nullptr ) {
                // Bike-rack test: a three-tile rack line beside the controls
                // and a bicycle parked next to it.
                int rack_part = -1;
                for( int ry = 1; ry <= 3; ++ry ) {
                    const point_rel_ms rack_mount( ctrl_mount.x() + 1, ctrl_mount.y() + ry );
                    if( veh->can_mount( rack_mount, vpart_id( "frame" ).obj() ).success() ) {
                        veh->install_part( here, rack_mount, vpart_id( "frame" ) );
                    }
                    const int part = veh->can_mount(
                                         rack_mount, vpart_id( "bike_rack" ).obj() ).success() ?
                                     veh->install_part( here, rack_mount,
                                                        vpart_id( "bike_rack" ) ) : -1;
                    if( part >= 0 && ry == 1 ) {
                        rack_part = part;
                    }
                }
                if( rack_part >= 0 ) {
                    here.add_vehicle_to_cache( veh );
                }
                const tripoint_bub_ms bike_pos( ctrl_pos.x() + 2, ctrl_pos.y() + 2,
                                                ctrl_pos.z() );
                vehicle *bike = nullptr;
                if( here.inbounds( bike_pos ) && !here.veh_at( bike_pos ) ) {
                    bike = here.add_vehicle( vproto_id( "bicycle" ), bike_pos, 90_degrees, 0,
                                             veh_spawn_status::PRISTINE, false, true );
                }
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f, "test bikerack rack=%d bike=%d pos=%d,%d\n",
                                  rack_part, bike != nullptr ? 1 : 0,
                                  bike_pos.x(), bike_pos.y() );
                    std::fclose( f );
                }
            }
            if( std::getenv( "DDA_MP_TEST_PET" ) != nullptr ) {
                // Pet-menu test: a friendly pet horse next to the avatar.
                const tripoint_bub_ms mon_pos( ctrl_pos.x() + 1, ctrl_pos.y() + 1,
                                               ctrl_pos.z() );
                monster *pet = nullptr;
                if( here.inbounds( mon_pos ) && !here.veh_at( mon_pos ) &&
                    g->is_empty( mon_pos ) ) {
                    pet = g->place_critter_at( mtype_id( "mon_horse" ), mon_pos );
                    if( pet != nullptr ) {
                        pet->friendly = -1;
                        pet->add_effect( efftype_id( "pet" ), 1_hours, true );
                    }
                }
                av.set_skill_level( skill_id( "survival" ), 5 );
                mp_test_pet_horse_pos = mon_pos;
                mp_test_pet_ready = pet != nullptr;
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f, "test pet horse=%d pos=%d,%d av=%d,%d\n",
                                  pet != nullptr ? 1 : 0, mon_pos.x(), mon_pos.y(),
                                  ctrl_pos.x(), ctrl_pos.y() );
                    std::fclose( f );
                }
            }
            if( std::getenv( "DDA_MP_TEST_NPC" ) != nullptr ) {
                // NPC-menu test: put an existing NPC next to the avatar and
                // make it friendly/awake so swap positions is available.
                const tripoint_bub_ms npc_pos( ctrl_pos.x() + 1, ctrl_pos.y() + 1,
                                               ctrl_pos.z() );
                npc *target = nullptr;
                for( npc &guy : g->all_npcs() ) {
                    if( &guy == &av || guy.is_dead() ||
                        guy.get_unique_id().rfind( "netplay_avatar:", 0 ) == 0 ) {
                        continue;
                    }
                    target = &guy;
                    break;
                }
                if( target != nullptr && here.inbounds( npc_pos ) ) {
                    target->setpos( here, npc_pos );
                    target->set_attitude( NPCATT_FOLLOW );
                    target->op_of_u.trust = 10;
                    target->remove_effect( efftype_id( "sleep" ) );
                    if( std::getenv( "DDA_MP_TEST_TRADE" ) != nullptr ) {
                        target->wear_item( item( itype_id( "backpack" ) ), false );
                    }
                }
                mp_test_npc_pos = npc_pos;
                mp_test_npc_avatar_pos = ctrl_pos;
                mp_test_npc_ready = target != nullptr;
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f, "test npc target=%d pos=%d,%d av=%d,%d name=%s\n",
                                  target != nullptr ? 1 : 0, npc_pos.x(), npc_pos.y(),
                                  ctrl_pos.x(), ctrl_pos.y(),
                                  target != nullptr ? target->get_name().c_str() : "" );
                    std::fclose( f );
                }
            }
            if( std::getenv( "DDA_MP_TEST_COMPUTER" ) != nullptr ) {
                // Console test: a computer next to the avatar with one
                // activatable option.
                const tripoint_bub_ms comp_pos( ctrl_pos.x() + 1, ctrl_pos.y() + 1,
                                                ctrl_pos.z() );
                computer *comp = nullptr;
                if( here.inbounds( comp_pos ) ) {
                    here.furn_set( comp_pos, furn_str_id( "f_console" ) );
                    comp = here.add_computer( comp_pos, "Netplay Test Console", 0 );
                    if( comp != nullptr ) {
                        comp->add_option( "Run test action", COMPACT_OPEN, 0 );
                    }
                }
                mp_test_computer_pos = comp_pos;
                mp_test_computer_ready = comp != nullptr;
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f, "test computer comp=%d pos=%d,%d options=%d\n",
                                  comp != nullptr ? 1 : 0, comp_pos.x(), comp_pos.y(),
                                  comp != nullptr ? static_cast<int>( comp->options.size() ) : 0 );
                    std::fclose( f );
                }
            }
            if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                const tripoint_bub_ms seed_pos = seed_part >= 0 ?
                                                 veh->bub_part_pos( here, seed_part ) :
                                                 ctrl_pos;
                const optional_vpart_position vp_seed = here.veh_at( seed_pos );
                std::fprintf( f, "test utility pos=%d,%d seed=%d cargo=%d\n",
                              ctrl_pos.x(), ctrl_pos.y(), seed_part,
                              vp_seed && vp_seed->cargo().has_value() ? 1 : 0 );
                std::fclose( f );
            }
        }
        // The test avatar has only worn clothes; give it a backpack so the
        // fuel container is not dropped on the ground.
        av.wear_item( item( itype_id( "backpack" ) ), false );
        item can( itype_id( "bottle_plastic" ) );
        item gas( itype_id( "gasoline" ), calendar::turn, 200 );
        can.put_in( gas, pocket_type::CONTAINER );
        const int can_stacks = can.num_item_stacks();
        av.i_add_or_drop( can );
        // A spare beeper for the automated install command: complete_vehicle
        // consumes the base part item, and DEBUG_HS only skips the requirement
        // check, not consume_items().
        item beeper_item( itype_id( "beeper" ) );
        av.i_add_or_drop( beeper_item );
        if( mp_turret_test ) {
            // Short magazine fits the test backpack; long STANAGs can be
            // dropped for length even when spare volume exists.
            item magazine( itype_id( "stanag10" ) );
            magazine.ammo_set( itype_id( "556" ), 10 );
            av.i_add_or_drop( magazine );
        }
        if( std::getenv( "DDA_MP_TEST_HOTWIRE" ) != nullptr ) {
            veh->is_locked = true;
            veh->is_alarm_on = false;
            // The stock car spawn can come with an empty battery; charge it so
            // the post-hotwire take-control path can start the engine.
            for( int i = 0; i < veh->part_count(); ++i ) {
                if( veh->part( i ).is_battery() ) {
                    veh->part( i ).ammo_set( itype_id( "battery" ), 1000 );
                }
            }
            av.set_skill_level( skill_id( "mechanics" ), 10 );
            item screwdriver( itype_id( "screwdriver" ) );
            av.i_add_or_drop( screwdriver );
        }
        if( std::getenv( "DDA_MP_TEST_FAUCET" ) != nullptr ) {
            // Faucet-fill test: install a faucet plus a dedicated water tank,
            // keep the stock tank on gasoline so the engine still starts, and
            // give the avatar an empty bottle.
            veh->install_part( here, point_rel_ms( 0, 0 ), vpart_id( "water_faucet" ) );
            const int water_tank = veh->install_part( here, point_rel_ms( 0, 0 ),
                                                      vpart_id( "tank" ) );
            for( int i = 0; i < veh->part_count(); ++i ) {
                vehicle_part &pt = veh->part( i );
                if( pt.is_battery() ) {
                    pt.ammo_set( itype_id( "battery" ), 1000 );
                } else if( pt.is_tank() ) {
                    if( i == water_tank ) {
                        pt.ammo_set( itype_water_clean, 200 );
                    } else {
                        pt.ammo_set( itype_id( "gasoline" ), 200 );
                    }
                }
            }
            item empty_bottle( itype_id( "bottle_plastic" ) );
            av.i_add_or_drop( empty_bottle );
        }
        if( std::getenv( "DDA_MP_TEST_OUTSIDE" ) != nullptr ) {
            // Place the avatar outside next to a station/controls tile so the
            // client examine has to request a host scan + streamed vehicle.
            tripoint_bub_ms ref_pos = veh->bub_part_pos( here, veh->part( 0 ) );
            for( int i = 0; i < veh->part_count(); ++i ) {
                const vehicle_part &pt = veh->part( i );
                if( pt.info().has_flag( "CONTROLS" ) ||
                    pt.info().has_flag( "WORKBENCH" ) ||
                    pt.info().has_flag( "VEH_TOOLS" ) ) {
                    ref_pos = veh->bub_part_pos( here, pt );
                    break;
                }
            }
            static const point outside_offs[] = {
                { 0, 1 }, { 1, 0 }, { 0, -1 }, { -1, 0 },
                { 1, 1 }, { 1, -1 }, { -1, 1 }, { -1, -1 }
            };
            for( const point &off : outside_offs ) {
                const tripoint_bub_ms p =
                    ref_pos + tripoint_rel_ms( off.x, off.y, 0 );
                if( here.inbounds( p ) && !here.veh_at( p ) && here.passable( p ) ) {
                    av.setpos( here, p, false );
                    break;
                }
            }
            if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                std::fprintf( f, "test outside pos=%d,%d\n", av.pos_bub().x(), av.pos_bub().y() );
                std::fclose( f );
            }
        }
        if( std::getenv( "DDA_MP_TEST_VEHICLE_DRAG" ) != nullptr ) {
            // Put the avatar beside the spawned car and grab it, so the next
            // direction key exercises grabbed_veh_move for a session avatar.
            const optional_vpart_position drag_vp = here.veh_at( av.pos_bub() );
            if( drag_vp ) {
                vehicle &drag_veh = drag_vp->vehicle();
                const tripoint_bub_ms veh_pos = drag_veh.pos_bub( here );
                static const point drag_offs[] = { { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 } };
                for( const point &off : drag_offs ) {
                    const tripoint_bub_ms p =
                        veh_pos + tripoint_rel_ms( off.x, off.y, 0 );
                    if( here.inbounds( p ) && !here.veh_at( p ) && here.passable( p ) &&
                        g->is_empty( p ) ) {
                        av.setpos( here, p, false );
                        av.set_str_base( 20 );
                        av.grab( object_type::VEHICLE,
                                 veh_pos - av.pos_bub() );
                        break;
                    }
                }
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f,
                                  "test vehicle drag setup av=%d,%d veh=%d,%d grab=%d,%d\n",
                                  av.pos_bub().x(), av.pos_bub().y(), veh_pos.x(),
                                  veh_pos.y(), av.grab_point.x(), av.grab_point.y() );
                    std::fclose( f );
                }
            }
        }
        if( std::getenv( "DDA_MP_TEST_CARGO_PICKUP" ) != nullptr ) {
            // DDA MP v4.0a-362: a charge stack in the trunk for the cargo
            // pickup/quantity test. The listing is requested directly for the
            // cargo tile, so no ground marker is needed.
            int cargo_part = -1;
            units::volume cargo_size = 0_ml;
            for( const vpart_reference &vpr : veh->get_any_parts( VPFLAG_CARGO ) ) {
                const vehicle_part &candidate = veh->part( vpr.part_index() );
                if( cargo_part < 0 || candidate.info().size > cargo_size ) {
                    cargo_part = static_cast<int>( vpr.part_index() );
                    cargo_size = candidate.info().size;
                }
            }
            int inserted = 0;
            if( cargo_part >= 0 ) {
                const char *count_env = std::getenv( "DDA_MP_TEST_CARGO_TOTAL" );
                const int total = count_env != nullptr ?
                                  std::max( 1, std::atoi( count_env ) ) : 5;
                if( std::getenv( "DDA_MP_TEST_CARGO_HEAVY" ) != nullptr ) {
                    // Force the full stack over the avatar's carry capacity so
                    // the partial-pickup capacity check is actually tested.
                    av.set_str_base( 1 );
                }
                item rocks( itype_id( "rock" ), calendar::turn, total );
                if( veh->add_item( here, veh->part( cargo_part ), rocks ) ) {
                    inserted = total;
                    // Stand on the chosen cargo tile so the pickup list at the
                    // avatar's vehicle sees the same part the test filled.
                    av.setpos( here, veh->bub_part_pos( here, veh->part( cargo_part ) ),
                               false );
                }
            }
            if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                std::fprintf( f, "test cargo fixture part=%d inserted=%d\n",
                              cargo_part, inserted );
                std::fclose( f );
            }
        }
        std::string inv;
        int inv_count = 0;
        for( item *it : av.inv_dump() ) {
            if( it == nullptr ) {
                continue;
            }
            if( inv_count < 12 ) {
                inv += it->typeId().str();
                inv += ',';
            }
            ++inv_count;
        }
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "test spawn car can_stacks=%d inv=%d types=%s\n",
                          can_stacks, inv_count, inv.c_str() );
            std::fclose( f );
        }
    }
}

/* DDA MP v4.0a-204: damaged/repairable vehicle parts for the client window. */
static void mp_send_vehicle_parts( int sid, npc &av )
{
    map &here = get_map();
    const optional_vpart_position vp = here.veh_at( av.pos_bub() );
    if( !vp ) {
        netplay::host_send_event_to_sid(
            sid, fork_text( "You are not in a vehicle." ), static_cast<int>( m_info ) );
        return;
    }
    vehicle &veh = vp->vehicle();
    std::string payload;
    int shown = 0;
    for( int i = 0; i < veh.part_count() && shown < 40; ++i ) {
        vehicle_part &pt = veh.part( i );
        if( pt.damage() <= 0 || !pt.is_repairable() ) {
            continue;
        }
        if( !payload.empty() ) {
            payload += '\x1f';
        }
        payload += std::to_string( i );
        payload += '\x1e';
        payload += pt.info().id.str();
        payload += '\x1e';
        payload += std::to_string( pt.damage_level() );
        payload += '\x1e';
        payload += pt.is_repairable() ? "1" : "0";
        ++shown;
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "vehicle parts sid=%d shown=%d total=%d\n",
                      sid, shown, veh.part_count() );
        std::fclose( f );
    }
    if( payload.empty() ) {
        netplay::host_send_event_to_sid(
            sid, fork_text( "No damaged parts." ), static_cast<int>( m_info ) );
    } else {
        netplay::host_send_event_to_sid( sid, payload,
                                         netplay::EVENT_VEHICLE_PARTS );
    }
}

/* DDA MP v4.0a-204: repair one selected part using the engine activity. */
static void mp_vehicle_repair( int sid, npc &av, int idx )
{
    map &here = get_map();
    const optional_vpart_position vp = here.veh_at( av.pos_bub() );
    if( !vp ) {
        netplay::host_send_event_to_sid(
            sid, fork_text( "You are not in a vehicle." ), static_cast<int>( m_info ) );
        return;
    }
    vehicle &veh = vp->vehicle();
    if( idx < 0 || idx >= veh.part_count() ) {
        netplay::host_send_event_to_sid(
            sid, fork_text( "That part can't be repaired." ), static_cast<int>( m_info ) );
        return;
    }
    vehicle_part &pt = veh.part( idx );
    if( pt.damage() <= 0 || !pt.is_repairable() ) {
        netplay::host_send_event_to_sid(
            sid, fork_text( "That part can't be repaired." ), static_cast<int>( m_info ) );
        return;
    }
    const vpart_info &vpinfo = pt.info();
    time_duration time = pt.is_broken()
                         ? vpinfo.install_time( av )
                         : vpinfo.repair_time( av ) * pt.get_base().repairable_levels();
    // DDA MP test hook: a full repair takes many turns; shorten it so the
    // automated run can verify completion.
    if( const char *fast = std::getenv( "DDA_MP_TEST_REPAIR_FAST" );
        fast != nullptr && fast[0] != '\0' ) {
        time = 5_seconds;
    }
    av_repair_pending[sid] = true;
    const point_rel_ms q = veh.coord_translate( pt.mount );
    av.set_moves( 0 );
    av.assign_activity( vehicle_activity_actor(
                            VEHICLE_REPAIR, time, &veh, veh.pos_abs() + q,
                            tripoint_rel_ms( pt.mount, 0 ), idx, vpinfo.id ) );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "vehicle repair start sid=%d part=%d broken=%d time=%d\n",
                      sid, idx, pt.is_broken() ? 1 : 0, to_turns<int>( time ) );
        std::fclose( f );
    }
}

/* DDA MP v4.0a-205: grab/release for a session avatar. Furniture dragging is
 * supported; vehicles still need the avatar-only vehicle drag path. */
static void mp_session_grab( int sid, npc &av, int dx, int dy )
{
    map &here = get_map();
    if( av.get_grab_type() != object_type::NONE ) {
        const tripoint_bub_ms p = av.pos_bub() + av.grab_point;
        if( const optional_vpart_position vp = here.veh_at( p ) ) {
            av.add_msg_if_player( _( "You release the %s." ), vp->vehicle().name );
        } else if( here.has_furn( p ) ) {
            av.add_msg_if_player( _( "You release the %s." ), here.furnname( p ) );
        }
        av.grab( object_type::NONE );
        return;
    }
    if( std::abs( dx ) > 1 || std::abs( dy ) > 1 || ( dx == 0 && dy == 0 ) ) {
        av.add_msg_if_player( m_info, _( "There's nothing to grab there!" ) );
        return;
    }
    const tripoint_rel_ms off( dx, dy, 0 );
    const tripoint_bub_ms p = av.pos_bub() + off;
    if( here.veh_at( p ) ) {
        av.add_msg_if_player( m_info,
                              _( "Vehicle dragging is not available to remote players yet." ) );
        return;
    }
    if( here.has_furn( p ) ) {
        if( !here.furn( p ).obj().is_movable() ) {
            av.add_msg_if_player( m_info, _( "You can not grab the %s." ), here.furnname( p ) );
            return;
        }
        av.grab( object_type::FURNITURE, off );
        av.add_msg_if_player( _( "You grab the %s." ), here.furnname( p ) );
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "grab sid=%d dx=%d dy=%d result=furniture\n", sid, dx, dy );
            std::fclose( f );
        }
        return;
    }
    av.add_msg_if_player( m_info, _( "There's nothing to grab there!" ) );
}

/* Test hook: put a bench next to the avatar, grab it and push it one tile. */
static void mp_test_grab_drag( int sid, npc &av )
{
    map &here = get_map();
    const tripoint_rel_ms off( 1, 0, 0 );
    const tripoint_bub_ms bench_pos = av.pos_bub() + off;
    if( !here.has_furn( bench_pos ) ) {
        here.furn_set( bench_pos, furn_str_id( "f_bench" ) );
    }
    av.grab( object_type::FURNITURE, off );
    av.assign_activity( move_furniture_activity_actor( off, false ) );
    const bool started = !av.activity.is_null();
    av.set_moves( 1000000 );
    for( int guard = 0; guard < 20 && av.activity; ++guard ) {
        av.process_activity();
    }
    const tripoint_bub_ms av_pos = av.pos_bub();
    const bool bench_at_new = here.has_furn( bench_pos + off );
    av.set_moves( 0 );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "test grab drag sid=%d started=%d bench_new=%d av=%d,%d activity=%d\n",
                      sid, started ? 1 : 0, bench_at_new ? 1 : 0, av_pos.x(), av_pos.y(),
                      av.activity ? 1 : 0 );
        std::fclose( f );
    }
    av.grab( object_type::NONE );
}

/* DDA MP v4.0a-354: the native zone manager runs on the client over a mirror
 * of the player faction's regular zones. Vehicle and personal zones stay on
 * the host; the commit replaces only the regular set. */
static std::vector<zone_data> mp_player_regular_zones()
{
    std::vector<zone_data> out;
    for( const zone_manager::ref_zone_data &ref : zone_manager::get_manager().get_zones() ) {
        const zone_data &z = ref.get();
        if( !z.get_is_vehicle() && !z.get_is_personal() ) {
            out.push_back( z );
        }
    }
    return out;
}

static std::string mp_zones_json( const std::vector<zone_data> &zones )
{
    std::ostringstream os;
    JsonOut js( os );
    js.write( zones );
    return os.str();
}

static uint32_t mp_zones_hash( const std::string &data )
{
    uint32_t h = 2166136261u;
    for( const unsigned char c : data ) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

static void mp_send_zones( int sid )
{
    const std::vector<zone_data> zones = mp_player_regular_zones();
    const std::string json = mp_zones_json( zones );
    const std::string payload = std::to_string( mp_zones_hash( json ) ) + '\x1f' + json;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "zones sid=%d shown=%d bytes=%d\n",
                      sid, static_cast<int>( zones.size() ),
                      static_cast<int>( json.size() ) );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid( sid, payload, netplay::EVENT_ZONES );
}

static std::map<const vehicle *, character_id> mp_vehicle_follow_targets;

void set_vehicle_follow_target( const vehicle &veh, const character_id &id )
{
    mp_vehicle_follow_targets[&veh] = id;
}

void clear_vehicle_follow_target( const vehicle &veh )
{
    mp_vehicle_follow_targets.erase( &veh );
}

static void mp_clear_vehicle_follow_targets()
{
    mp_vehicle_follow_targets.clear();
}

void clear_vehicle_follow_targets_for( const character_id &id )
{
    for( auto it = mp_vehicle_follow_targets.begin();
         it != mp_vehicle_follow_targets.end(); ) {
        if( it->second != id ) {
            ++it;
            continue;
        }
        vehicle *veh = const_cast<vehicle *>( it->first );
        if( veh != nullptr ) {
            veh->is_following = false;
            veh->is_patrolling = false;
            veh->autopilot_on = false;
            veh->is_autodriving = false;
            veh->cruise_velocity = 0;
        }
        it = mp_vehicle_follow_targets.erase( it );
    }
}

Character *vehicle_follow_target( const vehicle &veh )
{
    const auto it = mp_vehicle_follow_targets.find( &veh );
    if( it == mp_vehicle_follow_targets.end() ) {
        return nullptr;
    }
    if( it->second == get_avatar().getID() ) {
        return &get_avatar();
    }
    if( npc *n = g->critter_by_id<npc>( it->second ) ) {
        return n;
    }
    return nullptr;
}

Character &vehicle_follow_target_or( const vehicle &veh, Character &fallback )
{
    Character *target = vehicle_follow_target( veh );
    return target != nullptr ? *target : fallback;
}

namespace
{
using mp_intent_handler = std::function<bool( const netplay::intent_request & )>;

/// DDA MP v4.0a-291: vehicle control commands from the client's native ^ menu.
/// They share the host's engine calls; only the command id differs.
static bool mp_cmd_vehicle_autopilot( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.args.empty() ) {
        return true;
    }
    map &here = get_map();
    tripoint_bub_ms veh_pos = mp_vehicle_menu_target( in.sid, *av );
    optional_vpart_position vp = here.veh_at( veh_pos );
    if( !vp ) {
        vp = here.veh_at( av->pos_bub() );
    }
    if( !vp ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "You are not in a vehicle." ),
            static_cast<int>( m_info ) );
        return true;
    }
    vehicle &veh = vp->vehicle();
    g->mp_anchor_map_on( *av, true );
    {
        mp_player_character_scope scope( *av );
        switch( in.args[0] ) {
            case 0:
                veh.autopilot_on = true;
                veh.is_following = true;
                veh.is_patrolling = false;
                set_vehicle_follow_target( veh, av->getID() );
                if( !veh.engine_on ) {
                    veh.start_engines( here );
                }
                break;
            case 1:
                veh.autopilot_on = false;
                veh.is_following = false;
                veh.is_patrolling = false;
                clear_vehicle_follow_target( veh );
                veh.stop_engines( here );
                break;
            case 2:
                veh.precollision_on = !veh.precollision_on;
                break;
            case 3: {
                // Patrol: vanilla opens the zone manager when no patrol zone
                // is nearby; the client cannot draw host zones in that modal,
                // so create a small zone around the vehicle and start.
                const zone_type_id patrol( "VEHICLE_PATROL" );
                zone_manager &mgr = zone_manager::get_manager();
                if( !mgr.has_near( patrol, av->pos_abs(), MAX_VIEW_DISTANCE ) ) {
                    mgr.add( "Vehicle patrol", patrol, your_fac, false, true,
                             av->pos_abs() + tripoint_rel_ms( -1, -1, 0 ),
                             av->pos_abs() + tripoint_rel_ms( 1, 1, 0 ),
                             nullptr, true );
                }
                veh.enable_patrol( here );
                break;
            }
            default:
                break;
        }
    }
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "vehicle autopilot sid=%d mode=%d on=%d follow=%d cas=%d patrol=%d\n",
                      in.sid, in.args[0], veh.autopilot_on ? 1 : 0,
                      veh.is_following ? 1 : 0, veh.precollision_on ? 1 : 0,
                      veh.is_patrolling ? 1 : 0 );
        std::fclose( f );
    }
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_test_autopilot_verify( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const int expected = in.args.empty() ? 1 : in.args[0];
    map &here = get_map();
    int follow = 0;
    int target = -1;
    int ok = 0;
    if( const optional_vpart_position vp = here.veh_at( av->pos_bub() ) ) {
        vehicle &veh = vp->vehicle();
        follow = veh.is_following ? 1 : 0;
        Character *who = netplay::vehicle_follow_target( veh );
        target = who != nullptr ? who->getID().get_value() : -1;
        ok = expected != 0
             ? ( follow && who == av )
             : ( !follow && who == nullptr );
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "test autopilot verify sid=%d expected=%d follow=%d target=%d "
                      "avatar=%d ok=%d\n",
                      in.sid, expected, follow, target,
                      av->getID().get_value(), ok );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_vehicle_control( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    const optional_vpart_position vp = here.veh_at( av->pos_bub() );
    if( in.action == "vehicle_release" ) {
        av->controlling_vehicle = false;
        mp_ctrl_log( string_format( "release sid=%d drv=%d", in.sid,
                                    av->controlling_vehicle ? 1 : 0 ) );
        netplay::host_send_event_to_sid(
            in.sid, _( "You let go of the controls." ),
            static_cast<int>( m_info ) );
    } else if( in.action == "vehicle_handbrake" ) {
        mp_session_handbrake( in.sid, *av );
    } else if( in.action == "vehicle_toggle_tracking" ) {
        if( vp ) {
            vp->vehicle().toggle_tracking();
            mp_ctrl_log( string_format( "tracking sid=%d on=%d", in.sid,
                                        vp->vehicle().tracking_on ? 1 : 0 ) );
            netplay::host_send_event_to_sid(
                in.sid,
                vp->vehicle().tracking_on ?
                _( "You start keeping track of this vehicle's position." ) :
                _( "You stop keeping track of the vehicle position." ),
                static_cast<int>( m_info ) );
        }
    } else if( vp ) {
        vp->vehicle().honk_horn( here );
        mp_ctrl_log( string_format( "horn sid=%d veh=%d,%d", in.sid,
                                    vp->vehicle().pos_abs().x(),
                                    vp->vehicle().pos_abs().y() ) );
    }
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_vehicle_menu( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr ) {
        g->mp_anchor_map_on( *av, true );
        if( !av->controlling_vehicle ) {
            netplay::host_send_event_to_sid(
                in.sid, netplay::fork_text( "You are not driving." ),
                static_cast<int>( m_info ) );
        } else {
            av_vehicle_menu_off[in.sid] = point( 0, 0 );
            mp_send_vehicle_menu( in.sid, *av );
        }
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
    }
    return true;
}

static bool mp_vehicle_scan_adjacent( npc &av, tripoint_bub_ms &out )
{
    map &here = get_map();
    static const point offsets[] = {
        { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 },
        { 1, -1 }, { 1, 1 }, { -1, 1 }, { -1, -1 }
    };
    std::optional<tripoint_bub_ms> first;
    for( const point &off : offsets ) {
        const tripoint_bub_ms p =
            av.pos_bub() + tripoint_rel_ms( off.x, off.y, 0 );
        if( !here.inbounds( p ) ) {
            continue;
        }
        const optional_vpart_position vp = here.veh_at( p );
        if( !vp ) {
            continue;
        }
        if( vp->avail_part_with_feature( "VEH_TOOLS" ) ||
            vp->avail_part_with_feature( "WORKBENCH" ) ) {
            out = p;
            return true;
        }
        if( !first ) {
            first = p;
        }
    }
    if( first ) {
        out = *first;
        return true;
    }
    return false;
}

static bool mp_cmd_vehicle_menu_here( const netplay::intent_request &in )
{
    // DDA MP v4.0a-315: open the host interact menu at the avatar's tile even
    // when it is not driving (workbench, faucet, doors, ...).
    // DDA MP v4.0a-318: optional dx,dy target a reachable adjacent vehicle tile
    // (tool station, kitchen unit), matching vanilla examine.
    // DDA MP v4.0a-325: the sentinel -128,-128 asks the host to pick an
    // adjacent vehicle tile itself (the client saw vehicle parts in its
    // streamed cache but has no vehicle object there).
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const bool scan = in.args.size() >= 2 && in.args[0] == -128 && in.args[1] == -128;
    point off = in.args.size() >= 2 ? point( in.args[0], in.args[1] ) : point( 0, 0 );
    map &here = get_map();
    tripoint_bub_ms p = av->pos_bub() + tripoint_rel_ms( off.x, off.y, 0 );
    if( scan || !here.inbounds( p ) || !here.veh_at( p ) ) {
        if( !mp_vehicle_scan_adjacent( *av, p ) ) {
            av_vehicle_menu_off.erase( in.sid );
            netplay::host_send_event_to_sid(
                in.sid, netplay::fork_text( "There is no vehicle there." ),
                static_cast<int>( m_info ) );
            return true;
        }
        off = point( p.x() - av->pos_bub().x(), p.y() - av->pos_bub().y() );
    }
    av_vehicle_menu_off[in.sid] = off;
    g->mp_anchor_map_on( *av, true );
    // Stream the target vehicle before the menu: client-side native actions
    // (examine/workbench/turret/...) need a mirror at that tile.
    av_send_session_picture( in.sid, av->pos_bub(), av );
    mp_send_vehicle_menu_at( in.sid, *av, p );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_use_computer_at( npc &av, map &here, const tripoint_bub_ms &p )
{
    // DDA MP v4.0a-340: run the real computer_session for the session avatar.
    // Its uilists and query_ynq/query_any prompts are bridged to the client;
    // the terminal text itself stays on the host for now.
    if( av.is_blind() ) {
        av.add_msg_if_player( m_info, _( "You can not see a computer screen!" ) );
        return true;
    }
    computer *used = here.computer_at( p );
    if( used == nullptr ) {
        av.add_msg_if_player( m_bad, _( "The console doesn't display anything coherent." ) );
        return true;
    }
    if( used->eocs.empty() ) {
        mp_player_character_scope scope( av );
        computer_session( *used ).use();
    } else {
        dialogue d( get_talker_for( av ), get_talker_for( used ) );
        for( const effect_on_condition_id &eoc : used->eocs ) {
            eoc->activate( d );
        }
    }
    return true;
}

static bool mp_run_npc_menu( int sid, npc &av, npc &who )
{
    // DDA MP v4.0a-339: native NPC examine menu for the session avatar. The
    // menu itself is the vanilla uilist (bridged to the client); rows whose
    // UI is not ported yet stay disabled with an explicit note.
    if( who.get_unique_id().rfind( "netplay_avatar:", 0 ) == 0 ) {
        add_msg( _( "%s is a remote player's avatar." ), who.get_name() );
        return true;
    }
    enum choices : int {
        talk = 0,
        swap_pos,
        push,
        examine_wounds,
        examine_status,
        use_item,
        sort_armor,
        attack,
        disarm,
        steal,
        trade
    };
    const bool obeys = who.is_friendly( av ) && !who.in_sleep_state();
    uilist menu;
    menu.text = string_format( _( "What to do with %s?" ), who.disp_name() );
    menu.addentry( talk, true, 't', _( "Talk" ) );
    menu.addentry( swap_pos, obeys && !who.is_mounted() && !av.is_mounted(),
                   's', _( "Swap positions" ) );
    menu.addentry( push, ( !who.is_enemy() && !who.in_sleep_state() ) &&
                   !who.is_mounted(), 'p', _( "Push away" ) );
    menu.addentry( examine_wounds, false, 'w',
                   _( "Examine wounds (netplay: body window not ported yet)" ) );
    menu.addentry( examine_status, false, 'e',
                   _( "Examine status (netplay: bodygraph not ported yet)" ) );
    menu.addentry( use_item, false, 'i',
                   _( "Use item on (netplay: inventory UI not ported yet)" ) );
    menu.addentry( sort_armor, false, 'r',
                   _( "Sort armor (netplay: armor UI not ported yet)" ) );
    menu.addentry( attack, true, 'a', _( "Attack" ) );
    if( who.is_friendly( av ) ) {
        menu.addentry( trade, true, 'b', _( "Trade" ) );
    } else {
        menu.addentry( disarm, false, 'd',
                       _( "Disarm (netplay: avatar-only action)" ) );
        menu.addentry( steal, false, 'S',
                       _( "Steal (netplay: inventory UI not ported yet)" ) );
    }
    menu.query();
    const int choice = menu.ret;
    if( choice == talk ) {
        talk_to_npc( av, who );
    } else if( choice == trade ) {
        netplay::host_send_native_trade( sid, who, 0 );
    } else if( choice == swap_pos ) {
        if( !g->prompt_dangerous_tile( who.pos_bub() ) ) {
            return true;
        }
        if( av.get_grab_type() == object_type::NONE ) {
            add_msg( _( "You swap places with %s." ), who.get_name() );
            g->swap_critters( av, who );
            av.mod_moves( -200 );
        } else {
            add_msg( _( "You cannot swap places while grabbing something." ) );
        }
    } else if( choice == push ) {
        if( !obeys ) {
            if( !query_yn( _( "%s may be upset by this.  Continue?" ), who.name ) ) {
                return true;
            }
            npc_opinion &attitude = who.op_of_u;
            attitude.anger += 3;
            attitude.trust -= 3;
            attitude.value -= 1;
            who.form_opinion( av );
        }
        const tripoint_bub_ms oldpos = who.pos_bub();
        who.move_away_from( av.pos_bub(), true );
        av.mod_moves( -20 );
        if( oldpos != who.pos_bub() ) {
            add_msg( _( "%s moves out of the way." ), who.get_name() );
        } else {
            add_msg( m_warning, _( "%s has nowhere to go!" ), who.get_name() );
        }
    } else if( choice == attack ) {
        if( who.is_enemy() || query_yn( _( "You may be attacked!  Proceed?" ) ) ) {
            av.melee_attack( who, true );
            who.on_attacked( av );
        }
    }
    return true;
}

static bool mp_cmd_examine_at( const netplay::intent_request &in )
{
    // DDA MP v4.0a-331: the client resolved choose_adjacent_highlight and sent
    // the chosen tile. Mirror game::examine(p): vehicle tiles open the
    // interact_with menu, then part_con/trap/terrain/furniture/console run for
    // the session avatar. Host-side-only screens stay unsupported.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.args.size() < 2 ) {
        return true;
    }
    const int dx = in.args[0];
    const int dy = in.args[1];
    const bool with_pickup = in.data == "pickup";
    if( std::abs( dx ) > 1 || std::abs( dy ) > 1 ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "That tile is too far away." ), static_cast<int>( m_info ) );
        return true;
    }
    map &here = get_map();
    const tripoint_bub_ms p = av->pos_bub() + tripoint_rel_ms( dx, dy, 0 );
    if( !here.inbounds( p ) ) {
        return true;
    }
    if( here.impassable_field_at( p ) ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "There is nothing that can be examined nearby." ),
            static_cast<int>( m_info ) );
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    if( here.veh_at( p ) ) {
        av_vehicle_menu_off[in.sid] = point( dx, dy );
        av_send_session_picture( in.sid, av->pos_bub(), av );
        mp_send_vehicle_menu_at( in.sid, *av, p );
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
        mp_ctrl_log( string_format( "examine_at sid=%d dx=%d dy=%d vehicle=1",
                                    in.sid, dx, dy ) );
        return true;
    }
    if( !can_examine_at( here, p, with_pickup ) ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "There is nothing that can be examined nearby." ),
            static_cast<int>( m_info ) );
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
        return true;
    }
    const std::size_t msg_before = Messages::generation();
    {
        mp_quiet_remote_data quiet;
        mp_player_character_scope scope( *av );
        av->manual_examine = true;
        bool creature_handled = false;
        Creature *creature = get_creature_tracker().creature_at( p );
        if( creature != nullptr && !creature->is_avatar() ) {
            if( monster *mon = dynamic_cast<monster *>( creature ) ) {
                if( mon->has_effect( efftype_id( "pet" ) ) && !av->is_mounted() ) {
                    creature_handled = monexamine::pet_menu( *mon );
                } else if( mon->has_flag( mon_flag_RIDEABLE_MECH ) &&
                           !mon->has_effect( efftype_id( "pet" ) ) ) {
                    creature_handled = monexamine::mech_hack( *mon );
                } else if( mon->has_flag( mon_flag_PAY_BOT ) ) {
                    creature_handled = monexamine::pay_bot( *mon );
                } else if( mon->attitude_to( *av ) == Creature::Attitude::FRIENDLY &&
                           !av->is_mounted() ) {
                    creature_handled = monexamine::mfriend_menu( *mon );
                } else {
                    av->add_msg_if_player( m_info, _( "There is a %s." ),
                                           mon->disp_name() );
                }
            } else if( npc *np = dynamic_cast<npc *>( creature ) ) {
                // DDA MP v4.0a-339: native NPC menu; talk/trade rows stay
                // disabled until their UIs are ported.
                creature_handled = mp_run_npc_menu( in.sid, *av, *np );
            }
        }
        if( !creature_handled ) {
            iexamine::part_con( *av, p );
            here.tr_at( p ).examine( p, *av );
            if( here.has_flag( ter_furn_flag::TFLAG_CONSOLE, p ) ) {
                if( av->is_mounted() ) {
                    av->add_msg_if_player( m_warning,
                                           _( "You cannot use a console while mounted." ) );
                } else {
                    mp_use_computer_at( *av, here, p );
                }
            } else if( here.has_furn( p ) ) {
                if( !av->cant_do_mounted() &&
                    ( here.has_flag( "FREE_TO_EXAMINE", p ) ||
                      g->warn_player_maybe_anger_local_faction( false, true ) ) ) {
                    here.furn( p ).obj().examine( *av, p );
                }
            } else if( here.ter( p ).obj().can_examine( p ) && !av->is_mounted() ) {
                if( here.has_flag( "FREE_TO_EXAMINE", p ) ||
                    g->warn_player_maybe_anger_local_faction( false, true ) ) {
                    here.ter( p ).obj().examine( *av, p );
                }
            }
        }
        av->manual_examine = false;
    }
    if( with_pickup && here.has_items( p ) && !av->is_mounted() &&
        !here.has_flag( ter_furn_flag::TFLAG_NO_PICKUP_ON_EXAMINE, p ) &&
        !here.only_liquid_in_liquidcont( p ) ) {
        std::vector<tripoint_bub_ms> one{ p };
        mp_send_pickup_listing( in.sid, *av, one );
    }
    mp_forward_new_messages( in.sid, msg_before );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    mp_ctrl_log( string_format( "examine_at sid=%d dx=%d dy=%d pickup=%d",
                                in.sid, dx, dy, with_pickup ? 1 : 0 ) );
    return true;
}

static bool mp_cmd_vehicle_use_tool( const netplay::intent_request &in )
{
    // DDA MP v4.0a-318: "Use <tool>" on a VEH_TOOLS station. The host builds
    // the pseudo tool, charges it from the vehicle battery/tank and invokes
    // the stock iuse on the session avatar.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.data.empty() ) {
        return true;
    }
    map &here = get_map();
    const tripoint_bub_ms p = mp_vehicle_menu_target( in.sid, *av );
    const optional_vpart_position vp = here.veh_at( p );
    if( !vp ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "There is no vehicle there." ),
            static_cast<int>( m_info ) );
        return true;
    }
    const itype_id tool( in.data );
    if( !tool.is_valid() ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "Unknown tool." ), static_cast<int>( m_info ) );
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    const std::size_t msg_before = Messages::generation();
    const int moves_before = av->get_moves();
    bool ok = false;
    try {
        mp_quiet_remote_data quiet;
        mp_player_character_scope scope( *av );
        ok = vehicle::use_vehicle_tool( vp->vehicle(), &here, vp->pos_bub( here ), tool );
    } catch( const std::exception &e ) {
        mp_ctrl_log( string_format( "vehicle tool failed: %s", e.what() ) );
    } catch( ... ) {
        mp_ctrl_log( "vehicle tool failed" );
    }
    mp_ctrl_log( string_format( "vehicle tool sid=%d tool=%s pos=%d,%d ok=%d",
                                in.sid, tool.str(), p.x(), p.y(), ok ? 1 : 0 ) );
    if( !ok ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "You can't use that tool right now." ),
            static_cast<int>( m_info ) );
    }
    netplay::host_forward_new_messages( in.sid, msg_before );
    const int moves_after = av->get_moves();
    if( moves_after < moves_before ) {
        av_move_pool[in.sid] = std::max( 0, moves_after );
        av->set_moves( av_move_pool[in.sid] );
        if( av_move_pool[in.sid] <= 0 ) {
            av_mark_acted( in.sid );
        }
    }
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_vehicle_tool_attach( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.data.empty() || in.args.size() < 3 ) {
        return true;
    }
    map &here = get_map();
    const tripoint_bub_ms p = av->pos_bub() +
                              tripoint_rel_ms( in.args[1], in.args[2], 0 );
    const optional_vpart_position vp = here.veh_at( p );
    if( !vp ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "There is no vehicle there." ),
            static_cast<int>( m_info ) );
        return true;
    }
    vehicle &veh = vp->vehicle();
    const int part_idx = in.args[0];
    if( part_idx < 0 || part_idx >= veh.part_count() ) {
        return true;
    }
    const vehicle_part &vp_target = veh.part( part_idx );
    if( !vp_target.info().toolkit_info ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "That vehicle part cannot hold tools." ),
            static_cast<int>( m_info ) );
        return true;
    }
    // The tool may sit in a pocket inside a worn container; walk the whole
    // carried tree instead of only the top-level inv_dump() rows.
    const item *found = nullptr;
    av->visit_items( [&]( const item_location &cand ) {
        if( cand && cand->get_var( "mp_uid", std::string() ) == in.data ) {
            found = cand.get_item();
            return VisitResponse::ABORT;
        }
        return VisitResponse::NEXT;
    } );
    if( found == nullptr ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "That tool is no longer in your inventory." ),
            static_cast<int>( m_info ) );
        return true;
    }
    std::set<itype_id> allowed_types = vp_target.info().toolkit_info->allowed_types;
    for( const std::pair<const item, int> &pair : veh.prepare_tools( here, vp_target ) ) {
        allowed_types.erase( pair.first.typeId() ); // one tool of each kind max
    }
    if( allowed_types.count( found->typeId() ) == 0 ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "That tool cannot be attached there." ),
            static_cast<int>( m_info ) );
        return true;
    }
    item attached = *found;
    av->i_rem( found );
    veh.attach_tool( part_idx, attached );
    veh.invalidate_mass();
    av->invalidate_crafting_inventory();
    const int tool_count = static_cast<int>( veh.get_tools( veh.part( part_idx ) ).size() );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "vehicle tool attach sid=%d part=%d uid=%s tools=%d ok=1\n",
                      in.sid, part_idx, in.data.c_str(), tool_count );
        std::fclose( f );
    }
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_vehicle_smart_engine( const netplay::intent_request &in )
{
    // DDA MP v4.0a-319: the client edited smart controller thresholds; apply
    // them to the authoritative vehicle and enable every controller part.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const tripoint_bub_ms p = mp_vehicle_menu_target( in.sid, *av );
    const optional_vpart_position vp = get_map().veh_at( p );
    if( !vp ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "There is no vehicle there." ),
            static_cast<int>( m_info ) );
        return true;
    }
    vehicle &veh = vp->vehicle();
    if( !veh.smart_controller_cfg ) {
        veh.smart_controller_cfg = smart_controller_config();
    }
    const bool enabled = !in.args.empty() && in.args[0] != 0;
    int lo = in.args.size() > 1 ? in.args[1] : veh.smart_controller_cfg->battery_lo;
    int hi = in.args.size() > 2 ? in.args[2] : veh.smart_controller_cfg->battery_hi;
    lo = std::clamp( lo, 5, 90 );
    hi = std::clamp( hi, lo + 5, 100 );
    veh.smart_controller_cfg->battery_lo = lo;
    veh.smart_controller_cfg->battery_hi = hi;
    int controllers = 0;
    for( int i = 0; i < veh.part_count(); ++i ) {
        vehicle_part &pt = veh.part( i );
        if( pt.info().has_flag( "SMART_ENGINE_CONTROLLER" ) ) {
            pt.enabled = enabled;
            ++controllers;
        }
    }
    mp_ctrl_log( string_format(
                     "vehicle smart engine sid=%d enabled=%d lo=%d hi=%d parts=%d",
                     in.sid, enabled ? 1 : 0, lo, hi, controllers ) );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    return true;
}

static bool mp_cmd_vehicle_turret_reload( const netplay::intent_request &in )
{
    // DDA MP v4.0a-320: reload a turret with the exact carried magazine/ammo
    // the client selected (uid). The host starts the stock reload activity on
    // the session avatar.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.data.empty() ) {
        return true;
    }
    map &here = get_map();
    const tripoint_bub_ms p = mp_vehicle_menu_target( in.sid, *av );
    const optional_vpart_position vp = here.veh_at( p );
    if( !vp ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "There is no vehicle there." ),
            static_cast<int>( m_info ) );
        return true;
    }
    vehicle &veh = vp->vehicle();
    turret_data turret = veh.turret_query( &here, p );
    if( !turret || !turret.can_reload() ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "There is no reloadable turret there." ),
            static_cast<int>( m_info ) );
        return true;
    }
    item_location ammo = av_find_by_uid( *av, in.data );
    if( !ammo ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "That ammo moved." ), static_cast<int>( m_info ) );
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    const std::size_t msg_before = Messages::generation();
    bool ok = false;
    {
        mp_quiet_remote_data quiet;
        mp_player_character_scope scope( *av );
        item::reload_option opt( av, turret.base(), ammo,
                                 item::reload_option::POCKET_FALLBACK );
        if( opt ) {
            reload_activity_actor reload_act( std::move( opt ) );
            av->assign_activity( reload_act );
            ok = true;
        }
    }
    mp_ctrl_log( string_format(
                     "vehicle turret reload sid=%d pos=%d,%d ammo=%s ok=%d activity=%d",
                     in.sid, p.x(), p.y(), in.data.c_str(), ok ? 1 : 0,
                     av->activity ? 1 : 0 ) );
    if( !ok ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "You can't reload that turret with this ammo." ),
            static_cast<int>( m_info ) );
    }
    if( ok && std::getenv( "DDA_MP_TEST_TURRET" ) != nullptr && av->activity ) {
        // Test shortcut: complete the reload immediately.
        av->set_moves( av->activity.moves_left + 100 );
        for( int guard = 0; guard < 50 && av->activity; ++guard ) {
            av->process_activity();
        }
    }
    turret_data after = veh.turret_query( &here, p );
    const bool after_valid = static_cast<bool>( after );
    const item_location after_base = after_valid ? after.base() : item_location();
    mp_ctrl_log( string_format(
                     "vehicle turret reload done sid=%d mag=%d ammo=%d activity=%d",
                     in.sid,
                     after_base && after_base->magazine_current() ? 1 : 0,
                     after_valid ? after.ammo_remaining() : 0,
                     av->activity ? 1 : 0 ) );
    netplay::host_forward_new_messages( in.sid, msg_before );
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_vehicle_turret_fire( const netplay::intent_request &in )
{
    // DDA MP v4.0a-321: fire the turret at the menu tile at a client-chosen
    // offset. Range/LOS are checked on the authoritative map.
    if( in.args.size() < 2 ) {
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    map &here = get_map();
    const tripoint_bub_ms p = mp_vehicle_menu_target( in.sid, *av );
    const optional_vpart_position vp = here.veh_at( p );
    if( !vp ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "There is no vehicle there." ),
            static_cast<int>( m_info ) );
        return true;
    }
    vehicle &veh = vp->vehicle();
    const int mode = in.args.size() > 2 ? in.args[2] : 0;
    g->mp_anchor_map_on( *av, true );
    const tripoint_bub_ms target =
        av->pos_bub() + tripoint_rel_ms( in.args[0], in.args[1], 0 );
    const tripoint_abs_ms abs_target = here.get_abs( target );
    const int dist = std::max( std::abs( in.args[0] ), std::abs( in.args[1] ) );
    if( dist < 1 ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "You can't aim there." ),
            static_cast<int>( m_info ) );
    } else if( !av->sees( here, target ) ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "You don't have a clear shot." ),
            static_cast<int>( m_info ) );
    } else {
        const std::size_t msg_before = Messages::generation();
        int shots = 0;
        int fired = 0;
        int targeted = 0;
        const auto ready_turrets = [&veh]( bool automatic ) {
            std::vector<vehicle_part *> res;
            for( vehicle_part *t : veh.turrets() ) {
                if( t->enabled != automatic ) {
                    continue;
                }
                turret_data td = veh.turret_query( *t );
                if( td.query() == turret_data::status::ready ) {
                    res.push_back( t );
                }
            }
            return res;
        };
        if( mode == 2 ) {
            // Override automatic turrets: set a manual target, do not fire.
            int enabled_count = 0;
            int power_disabled_count = 0;
            for( vehicle_part *t : veh.turrets() ) {
                enabled_count += t->enabled ? 1 : 0;
                power_disabled_count += t->power_disabled ? 1 : 0;
            }
            const std::vector<vehicle_part *> turrets = ready_turrets( true );
            for( vehicle_part *t : turrets ) {
                turret_data td = veh.turret_query( *t );
                if( td && td.in_range( abs_target ) ) {
                    t->target.second = abs_target;
                    ++targeted;
                }
            }
            if( targeted > 0 ) {
                av->mod_moves( -( 100 - 5 * av->get_int() ) );
            }
            mp_ctrl_log( string_format(
                             "vehicle turret aim auto sid=%d target=%d,%d targeted=%d enabled=%d power_disabled=%d",
                             in.sid, in.args[0], in.args[1], targeted, enabled_count,
                             power_disabled_count ) );
        } else {
            std::vector<vehicle_part *> turrets;
            if( mode == 1 ) {
                turrets = ready_turrets( false );
            } else {
                turrets = veh.get_parts_at( &here, p, "TURRET", part_status_flag::any );
            }
            for( vehicle_part *t : turrets ) {
                turret_data td = veh.turret_query( *t );
                if( td && td.in_range( abs_target ) ) {
                    shots += td.fire( *av, &here, target );
                    ++fired;
                }
            }
            turret_data after = veh.turret_query( &here, p );
            mp_ctrl_log( string_format(
                             "vehicle turret fire sid=%d pos=%d,%d target=%d,%d mode=%d turrets=%d shots=%d ammo=%d",
                             in.sid, p.x(), p.y(), in.args[0], in.args[1], mode, fired, shots,
                             after ? after.ammo_remaining() : 0 ) );
        }
        if( fired == 0 && targeted == 0 ) {
            const std::string msg = mode == 2 ?
                                    netplay::fork_text( "No automatic turrets are ready." ) :
                                    mode == 1 ? netplay::fork_text( "No manual turrets are ready." ) :
                                    netplay::fork_text( "The turret is not ready to fire." );
            netplay::host_send_event_to_sid( in.sid, msg, static_cast<int>( m_info ) );
        }
        av_move_pool[in.sid] = std::max( 0, av->get_moves() );
        av->set_moves( av_move_pool[in.sid] );
        av_mark_acted( in.sid );
        if( av_move_pool[in.sid] <= 0 && !netplay::host_session_afk( in.sid ) &&
            !netplay::long_wait_active() ) {
            av_waiting_for_turn[in.sid] = true;
            netplay::host_send_hover_to_sid(
                in.sid, netplay::fork_text( "Waiting for other players..." ) );
        } else {
            netplay::host_send_hover_to_sid( in.sid, "" );
        }
        av_send_session_picture( in.sid, av->pos_bub(), av );
        mp_forward_new_messages( in.sid, msg_before );
    }
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_vehicle_activate_eoc( const netplay::intent_request &in )
{
    // DDA MP v4.0a-322: activate an EOC module on the authoritative vehicle.
    // The dialogue/EOC runs with the session avatar as the talker.
    if( in.args.empty() ) {
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    map &here = get_map();
    const tripoint_bub_ms p = mp_vehicle_menu_target( in.sid, *av );
    const optional_vpart_position vp = here.veh_at( p );
    if( !vp ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "There is no vehicle there." ),
            static_cast<int>( m_info ) );
        return true;
    }
    vehicle &veh = vp->vehicle();
    const int idx = in.args[0];
    if( idx < 0 || idx >= veh.part_count() ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "That module moved." ), static_cast<int>( m_info ) );
        return true;
    }
    vehicle_part &part = veh.part( idx );
    if( !part.info().has_flag( "EOC_ACTIVATION" ) || !part.info().activatable_eoc ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "That module is not activatable." ),
            static_cast<int>( m_info ) );
        return true;
    }
    if( veh.bub_part_pos( here, idx ) != p ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "That module is not there." ),
            static_cast<int>( m_info ) );
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    const std::size_t msg_before = Messages::generation();
    try {
        mp_quiet_remote_data quiet;
        mp_player_character_scope scope( *av );
        dialogue newDialog( get_talker_for( *av ), nullptr );
        part.info().activatable_eoc.value()->activate( newDialog );
    } catch( const std::exception &e ) {
        mp_ctrl_log( string_format( "vehicle eoc failed: %s", e.what() ) );
    } catch( ... ) {
        mp_ctrl_log( "vehicle eoc failed" );
    }
    mp_ctrl_log( string_format( "vehicle eoc sid=%d part=%d pos=%d,%d var=%s",
                                in.sid, idx, p.x(), p.y(),
                                av->get_value( "mp_test_eoc" ).str().c_str() ) );
    netplay::host_forward_new_messages( in.sid, msg_before );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_vehicle_engine_menu( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr ) {
        g->mp_anchor_map_on( *av, true );
        mp_send_engine_menu( in.sid, *av );
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
    }
    return true;
}

static bool mp_cmd_vehicle_remove( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.args.empty() ) {
        return true;
    }
    const optional_vpart_position vp = get_map().veh_at( av->pos_bub() );
    if( !vp ) {
        return true;
    }
    vehicle &veh = vp->vehicle();
    const int idx = in.args[0];
    if( idx < 0 || idx >= veh.part_count() ) {
        return true;
    }
    vehicle_part &pt = veh.part( idx );
    const point_rel_ms q = veh.coord_translate( pt.mount );
    av->set_moves( 100 );
    av->assign_activity( vehicle_activity_actor(
                             VEHICLE_REMOVE, pt.info().removal_time( *av ), &veh,
                             veh.pos_abs() + q, tripoint_rel_ms( pt.mount, 0 ), idx,
                             pt.info().id, item_location() ) );
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "vehicle remove sid=%d part=%d\n", in.sid, idx );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_vehicle_mend( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.args.empty() ) {
        return true;
    }
    const optional_vpart_position vp = get_map().veh_at( av->pos_bub() );
    if( !vp ) {
        return true;
    }
    vehicle &veh = vp->vehicle();
    const int idx = in.args[0];
    if( idx < 0 || idx >= veh.part_count() ) {
        return true;
    }
    av->mend_item( veh.part_base( idx ) );
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "vehicle mend sid=%d part=%d\n", in.sid, idx );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_vehicle_rename( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.data.empty() ) {
        return true;
    }
    if( const optional_vpart_position vp = get_map().veh_at( av->pos_bub() ) ) {
        vp->vehicle().name = in.data;
        if( vp->vehicle().tracking_on ) {
            overmap_buffer.remove_vehicle( &vp->vehicle() );
            overmap_buffer.add_vehicle( &vp->vehicle() );
        }
        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
            std::fprintf( f, "vehicle rename sid=%d name=%s\n", in.sid, in.data.c_str() );
            std::fclose( f );
        }
        av_send_session_picture( in.sid, av->pos_bub(), av );
    }
    return true;
}

static bool mp_cmd_vehicle_relabel( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.args.empty() ) {
        return true;
    }
    if( const optional_vpart_position vp = get_map().veh_at( av->pos_bub() ) ) {
        const int idx = in.args[0];
        if( idx >= 0 && idx < vp->vehicle().part_count() ) {
            vpart_position( vp->vehicle(), idx ).set_label( in.data );
            if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                std::fprintf( f, "vehicle relabel sid=%d part=%d label=%s\n",
                              in.sid, idx, in.data.c_str() );
                std::fclose( f );
            }
            av_send_session_picture( in.sid, av->pos_bub(), av );
        }
    }
    return true;
}

static bool mp_cmd_vehicle_siphon( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.args.empty() ) {
        return true;
    }
    const optional_vpart_position vp = get_map().veh_at( av->pos_bub() );
    if( !vp ) {
        return true;
    }
    vehicle &veh = vp->vehicle();
    const int idx = in.args[0];
    if( idx < 0 || idx >= veh.part_count() ) {
        return true;
    }
    vehicle_part &pt = veh.part( idx );
    int drained = 0;
    const item &base = pt.get_base();
    const int base_charges = base.empty() ? -1 : base.legacy_front().charges;
    if( pt.is_tank() && !base.empty() ) {
        item liquid( base.legacy_front() );
        const int charges = liquid.charges;
        if( charges > 0 ) {
            if( !in.data.empty() ) {
                // DDA MP v4.0a-307: the client picked a container; transfer
                // into that exact item and leave the remainder in the tank.
                item_location cont = av_find_by_uid( *av, in.data );
                if( !cont || !cont->is_watertight_container() ) {
                    netplay::host_send_event_to_sid(
                        in.sid, netplay::fork_text( "That container moved." ),
                        static_cast<int>( m_info ) );
                } else {
                    const int cap = cont->get_remaining_capacity_for_liquid( liquid, false );
                    if( cap > 0 ) {
                        drained = cont->fill_with( liquid, std::min( cap, charges ) );
                        if( drained > 0 ) {
                            veh.drain( get_map(), idx, drained );
                        }
                    }
                }
            } else {
                // No container selected: fill nearby containers, then spill.
                // handle_npc_liquid takes the item by value and always handles
                // the whole amount, so the tank drains fully.
                liquid_handler::handle_npc_liquid( liquid, *av );
                drained = charges;
                veh.drain( get_map(), idx, drained );
            }
        }
    }
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "vehicle siphon sid=%d part=%d drained=%d via_uid=%d tank=%d base_empty=%d base_charges=%d type=%s\n",
                      in.sid, idx, drained, in.data.empty() ? 0 : 1, pt.is_tank() ? 1 : 0,
                      base.empty() ? 1 : 0, base_charges, base.typeId().str().c_str() );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_vehicle_faucet_fill( const netplay::intent_request &in )
{
    // DDA MP v4.0a-312: fill a carried container from a vehicle water tank.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.data.empty() ) {
        return true;
    }
    // DDA MP v4.0a-318: the menu may be open on an adjacent vehicle tile.
    const optional_vpart_position vp =
        get_map().veh_at( mp_vehicle_menu_target( in.sid, *av ) );
    if( !vp ) {
        return true;
    }
    vehicle &veh = vp->vehicle();
    int tank_idx = -1;
    item water;
    for( const itype_id &preferred : { itype_water_clean, itype_water } ) {
        for( int i = 0; i < veh.part_count() && tank_idx < 0; ++i ) {
            vehicle_part &pt = veh.part( i );
            if( !pt.is_tank() ) {
                continue;
            }
            const item &base = pt.get_base();
            if( base.empty() ) {
                continue;
            }
            const item &liquid = base.legacy_front();
            if( liquid.typeId() == preferred && liquid.made_of( phase_id::LIQUID ) ) {
                tank_idx = i;
                water = liquid;
            }
        }
        if( tank_idx >= 0 ) {
            break;
        }
    }
    if( tank_idx < 0 || water.charges <= 0 ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "The vehicle has no water in its tanks." ),
            static_cast<int>( m_info ) );
        return true;
    }
    item_location cont = av_find_by_uid( *av, in.data );
    int filled = 0;
    if( !cont || !cont->is_watertight_container() ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "That container moved." ),
            static_cast<int>( m_info ) );
    } else {
        const int cap = cont->get_remaining_capacity_for_liquid( water, false );
        if( cap > 0 ) {
            filled = cont->fill_with( water, std::min( cap, water.charges ) );
            if( filled > 0 ) {
                veh.drain( get_map(), tank_idx, filled );
                netplay::host_send_event_fmt_to_sid(
                    in.sid, "You fill the %s with water.", { cont->tname() },
                    static_cast<int>( m_info ) );
            }
        } else {
            netplay::host_send_event_to_sid(
                in.sid, netplay::fork_text( "That container can't hold water." ),
                static_cast<int>( m_info ) );
        }
    }
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "vehicle faucet fill sid=%d part=%d filled=%d uid=%s\n",
                      in.sid, tank_idx, filled, in.data.c_str() );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_vehicle_lockpick( const netplay::intent_request &in )
{
    // DDA MP v4.0a-314: pick-only path for a locked vehicle door. The stock
    // iexamine::locked_object would call iuse::crowbar, whose pry branch opens
    // a host-side map cursor (choose_adjacent_highlight).
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    const std::size_t msg_before = Messages::generation();
    tripoint_bub_ms mp_lock_pos = mp_vehicle_menu_target( in.sid, *av );
    if( !get_map().veh_at( mp_lock_pos ) ) {
        mp_lock_pos = av->pos_bub();
    }
    iexamine::locked_object_pickable( *av, mp_lock_pos );
    mp_forward_new_messages( in.sid, msg_before );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_vehicle_unload( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const optional_vpart_position vp = get_map().veh_at( av->pos_bub() );
    if( !vp ) {
        return true;
    }
    map &here = get_map();
    vehicle &veh = vp->vehicle();
    std::vector<itype_id> fuels;
    for( const auto &e : veh.fuels_left() ) {
        const itype *type = item::find_type( e.first );
        if( e.first == fuel_type_battery || type->phase != phase_id::SOLID ) {
            continue;
        }
        fuels.push_back( e.first );
    }
    if( fuels.empty() ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
            std::fprintf( f, "vehicle unload sid=%d fuel=none removed=0\n", in.sid );
            std::fclose( f );
        }
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "The vehicle has no solid fuel left to remove." ),
            static_cast<int>( m_info ) );
        return true;
    }
    itype_id fuel = in.data.empty() ? fuels.front() : itype_id( in.data );
    if( std::find( fuels.begin(), fuels.end(), fuel ) == fuels.end() ) {
        fuel = fuels.front();
    }
    int qty = veh.fuel_left( here, fuel );
    int removed = 0;
    if( fuel == itype_plut_cell ) {
        if( qty >= PLUTONIUM_CHARGES ) {
            const int cells = qty / PLUTONIUM_CHARGES;
            item plutonium( fuel, calendar::turn, cells );
            av->i_add_or_drop( plutonium );
            removed = cells * PLUTONIUM_CHARGES;
            veh.drain( here, fuel, removed );
        }
    } else if( qty > 0 ) {
        item solid_fuel( fuel, calendar::turn, qty );
        av->i_add_or_drop( solid_fuel );
        removed = qty;
        veh.drain( here, fuel, qty );
    }
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "vehicle unload sid=%d fuel=%s removed=%d\n",
                      in.sid, fuel.str().c_str(), removed );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_vehicle_shape( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.args.empty() || in.data.empty() ) {
        return true;
    }
    if( const optional_vpart_position vp = get_map().veh_at( av->pos_bub() ) ) {
        const int idx = in.args[0];
        if( idx >= 0 && idx < vp->vehicle().part_count() ) {
            vehicle_part &pt = vp->vehicle().part( idx );
            const auto variant = pt.info().variants.find( in.data );
            if( variant != pt.info().variants.end() ) {
                pt.variant = in.data;
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f, "vehicle shape sid=%d part=%d variant=%s\n",
                                  in.sid, idx, in.data.c_str() );
                    std::fclose( f );
                }
                av_send_session_picture( in.sid, av->pos_bub(), av );
            }
        }
    }
    return true;
}

static bool mp_cmd_vehicle_crew( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.args.size() < 2 ) {
        return true;
    }
    const optional_vpart_position vp = get_map().veh_at( av->pos_bub() );
    if( !vp ) {
        return true;
    }
    vehicle &veh = vp->vehicle();
    const int idx = in.args[0];
    const int npc_id = in.args[1];
    if( idx < 0 || idx >= veh.part_count() ) {
        return true;
    }
    vehicle_part &pt = veh.part( idx );
    if( !pt.is_seat() ) {
        return true;
    }
    bool assigned = false;
    if( npc_id == 0 ) {
        pt.unset_crew();
        assigned = true;
    } else if( npc *who = g->critter_by_id<npc>( character_id( npc_id ) ) ) {
        assigned = veh.assign_seat( pt, *who );
    }
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "vehicle crew sid=%d part=%d npc=%d assigned=%d\n",
                      in.sid, idx, npc_id, assigned ? 1 : 0 );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_vehicle_install( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.data.empty() ) {
        return true;
    }
    const optional_vpart_position vp = get_map().veh_at( av->pos_bub() );
    if( !vp ) {
        return true;
    }
    vehicle &veh = vp->vehicle();
    const point_rel_ms mount = in.args.size() >= 2 ?
                               point_rel_ms( in.args[0], in.args[1] ) : point_rel_ms::zero;
    const vpart_id part_id( in.data );
    if( !part_id.is_valid() ) {
        return true;
    }
    const vpart_info &vpi = part_id.obj();
    if( std::getenv( "DDA_MP_TEST_SPAWN_CAR" ) != nullptr ) {
        av->set_mutation( trait_DEBUG_HS );
    }
    time_duration time = vpi.install_time( *av );
    if( av->has_trait( trait_DEBUG_HS ) ) {
        time = 1_seconds;
    }
    const point_rel_ms q = veh.coord_translate( mount );
    av->set_moves( 100 );
    av->assign_activity( vehicle_activity_actor(
                             VEHICLE_INSTALL, time, &veh, veh.pos_abs() + q,
                             tripoint_rel_ms( mount, 0 ), 0, part_id,
                             item_location() ) );
    // Test shortcut: finish the short activity immediately so the automated
    // run can assert the installed part without extra turns.
    if( std::getenv( "DDA_MP_TEST_SPAWN_CAR" ) != nullptr ) {
        static const activity_id mp_act_vehicle( "ACT_VEHICLE" );
        // The automated avatar has the base part but not every tool component,
        // and DEBUG_HS only bypasses the requirement check. Keep any stray
        // debugmsg from blocking the unattended host.
        debug_suppress_prompts( true );
        for( int guard = 0; guard < 10 && av->activity &&
             av->activity.id() == mp_act_vehicle; ++guard ) {
            av->process_activity();
        }
        debug_suppress_prompts( false );
    }
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    int installed = -1;
    for( int i = 0; i < veh.part_count(); ++i ) {
        if( veh.part( i ).info().id == part_id ) {
            installed = i;
            break;
        }
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "vehicle install sid=%d part=%s mount=%d,%d time=%d installed=%d parts=%d activity=%d\n",
                      in.sid, in.data.c_str(), mount.x(), mount.y(),
                      to_turns<int>( time ), installed, veh.part_count(),
                      av->activity ? 1 : 0 );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_vehicle_info( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const optional_vpart_position vp = get_map().veh_at( av->pos_bub() );
    if( !vp ) {
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "You are not in a vehicle." ),
            static_cast<int>( m_info ) );
        return true;
    }
    vehicle &veh = vp->vehicle();
    const std::pair<int, int> bat = veh.battery_power_level();
    int damaged = 0;
    for( int i = 0; i < veh.part_count(); ++i ) {
        if( veh.part( i ).damage() > 0 ) {
            ++damaged;
        }
    }
    std::string payload = veh.name;
    payload += '\x1e';
    payload += std::to_string( veh.velocity / 100 );
    payload += '\x1e';
    payload += std::to_string( veh.cruise_velocity / 100 );
    payload += '\x1e';
    payload += veh.engine_on ? "1" : "0";
    payload += '\x1e';
    payload += std::to_string( bat.first );
    payload += '\x1e';
    payload += std::to_string( bat.second );
    payload += '\x1e';
    payload += std::to_string( veh.part_count() );
    payload += '\x1e';
    payload += std::to_string( damaged );
    for( const std::pair<const itype_id, int> &fuel : veh.fuels_left() ) {
        if( fuel.first == itype_id( "battery" ) || fuel.second <= 0 ) {
            continue;
        }
        payload += '\x1f';
        payload += fuel.first.str();
        payload += '\x1e';
        payload += std::to_string( fuel.second );
    }
    netplay::host_send_event_to_sid( in.sid, payload, netplay::EVENT_VEHICLE_INFO );
    return true;
}

static bool mp_cmd_suicide( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr && !av->is_dead() ) {
        map &here = get_map();
        g->mp_anchor_map_on( *av, true );
        av->set_moves( 0 );
        av->die( &here, nullptr );
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "suicide sid=%d dead=%d\n", in.sid,
                          av->is_dead() ? 1 : 0 );
            std::fclose( f );
        }
        av_send_status( in.sid );
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
    }
    return true;
}

static bool mp_cmd_sort_armor( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr ) {
        std::vector<std::string> uids;
        std::string::size_type start = 0;
        while( start <= in.data.size() ) {
            const std::string::size_type sep = in.data.find( ',', start );
            const std::string uid = in.data.substr(
                                        start, sep == std::string::npos
                                        ? std::string::npos : sep - start );
            if( !uid.empty() ) {
                uids.push_back( uid );
            }
            if( sep == std::string::npos ) {
                break;
            }
            start = sep + 1;
        }
        av->worn.reorder_worn( uids );
        av->calc_encumbrance();
        av_send_status( in.sid );
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "sort armor sid=%d items=%d\n",
                          in.sid, static_cast<int>( uids.size() ) );
            std::fclose( f );
        }
    }
    return true;
}

static bool mp_cmd_movement_mode( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr ) {
        move_mode_id mode( in.data );
        // DDA MP v4.0a-385: the stock picker's "Cycle move mode" row. Cycle
        // from the current mode to the next one the avatar can actually use.
        if( in.data == "cycle" ) {
            const move_mode_id from = av->current_movement_mode();
            mode = from->cycle();
            for( size_t guard = 0; guard < 8 && mode != from &&
                 !av->can_switch_to( mode ); ++guard ) {
                mode = mode->cycle();
            }
        }
        if( mode.is_valid() && av->can_switch_to( mode ) ) {
            // DDA MP v4.0a-307: charge the same switch cost as the stock
            // movement-mode picker (can go negative; the round gate makes the
            // client wait for the next turn).
            const int cost = av->move_mode_switch_cost( av->current_movement_mode(), mode );
            av->set_movement_mode( mode );
            auto pool_it = av_move_pool.find( in.sid );
            if( pool_it != av_move_pool.end() ) {
                pool_it->second -= cost;
                av->set_moves( pool_it->second );
            }
            av_send_status( in.sid );
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "movement mode sid=%d mode=%s cost=%d pool=%d\n",
                              in.sid, mode.str().c_str(), cost,
                              pool_it != av_move_pool.end() ? pool_it->second : -9999 );
                std::fclose( f );
            }
        }
    }
    return true;
}

static bool mp_cmd_zones( const netplay::intent_request &in )
{
    if( av_session_npc( in.sid ) != nullptr ) {
        mp_send_zones( in.sid );
    }
    return true;
}

static bool mp_cmd_zones_commit( const netplay::intent_request &in )
{
    if( av_session_npc( in.sid ) == nullptr ) {
        return true;
    }
    const std::string::size_type sep = in.data.find( '\x1f' );
    if( sep == std::string::npos ) {
        return true;
    }
    const std::string expected_hash = in.data.substr( 0, sep );
    const std::string json = in.data.substr( sep + 1 );
    const std::string current_json = mp_zones_json( mp_player_regular_zones() );
    if( expected_hash != std::to_string( mp_zones_hash( current_json ) ) ) {
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "Zones changed on the host. Reopen the zone manager." ),
            static_cast<int>( m_info ) );
        mp_send_zones( in.sid );
        return true;
    }
    std::vector<zone_data> zones;
    try {
        JsonValue jv = json_loader::from_string( json );
        jv.read( zones );
    } catch( const std::exception &e ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "zones commit parse error sid=%d err=%s\n",
                          in.sid, e.what() );
            std::fclose( f );
        }
        return true;
    }
    int applied = 0;
    for( const zone_data &z : zones ) {
        if( !z.get_is_vehicle() && !z.get_is_personal() &&
            z.get_type().is_valid() ) {
            ++applied;
        }
    }
    zone_manager::get_manager().replace_regular_zones( your_fac, zones );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "zones commit sid=%d applied=%d\n", in.sid, applied );
        std::fclose( f );
    }
    mp_send_zones( in.sid );
    netplay::host_send_event_to_sid(
        in.sid, fork_text( "Zones updated." ), static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_test_multiclient_verify( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    int sessions = 0;
    int avatars = 0;
    int alive = 0;
    for( int sid : netplay::host_session_ids() ) {
        ++sessions;
        npc *who = av_session_npc( sid );
        if( who != nullptr ) {
            ++avatars;
            if( !who->is_dead() ) {
                ++alive;
            }
        }
    }
    const bool ok = sessions >= 2 && avatars >= 2 && alive >= 2;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "test multiclient verify sid=%d nick=%s ok=%d sessions=%d avatars=%d alive=%d\n",
                      in.sid, av->get_name().c_str(), ok ? 1 : 0, sessions, avatars, alive );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid,
        string_format( "multiclient ok=%d sessions=%d avatars=%d",
                       ok ? 1 : 0, sessions, avatars ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_test_save_pending = false;
static bool mp_test_save_done = false;
static int mp_test_save_sid = 0;

static bool mp_cmd_test_save_maps( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    if( mp_test_save_done ) {
        return true;
    }
    if( mp_test_save_pending ) {
        return true;
    }
    // Only a split avatar exercises the region fold. The client retries until
    // the test teleport has created the region.
    if( host_session_region( in.sid ) <= 0 ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
            std::fprintf( f, "test save maps not split sid=%d region=%d\n",
                          in.sid, static_cast<int>( host_session_region( in.sid ) ) );
            std::fclose( f );
        }
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "save test: waiting for split region." ),
            static_cast<int>( m_info ) );
        return true;
    }
    // The handler runs inside a region scope; saving there would free the
    // region map under the active bubble context. Schedule the save and run
    // it in host_pump_intents after the scope is gone.
    mp_test_save_pending = true;
    mp_test_save_sid = in.sid;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test save maps scheduled sid=%d region=%d\n",
                      in.sid, static_cast<int>( host_session_region( in.sid ) ) );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_test_uid_split( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    item stack( itype_id( "battery" ), calendar::turn, 10 );
    item_location first = av->i_add( stack );
    mp_tag_avatar_items( *av );
    if( !first || first->charges < 10 ) {
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "uid split fixture failed." ), static_cast<int>( m_bad ) );
        return true;
    }
    const std::string stack_uid = first->get_var( "mp_uid", std::string() );
    item half = first->split( 5 );
    const std::string half_uid = half.get_var( "mp_uid", std::string() );
    // Keep the halves in separate locations: mp_uid is ignored by stacking,
    // so adding the half back to the inventory would merge it into one stack
    // and hide the duplicate.
    item bag( itype_id( "backpack" ), calendar::turn );
    const bool bag_ok = bag.put_in( half, pocket_type::CONTAINER ).success();
    item_location bag_loc = bag_ok ? av->i_add( bag ) : item_location();
    mp_tag_avatar_items( *av );
    if( !bag_ok || !bag_loc ) {
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "uid split fixture failed." ), static_cast<int>( m_bad ) );
        return true;
    }
    std::set<std::string> seen;
    int total = 0;
    bool duplicates = false;
    std::function<void( item_location )> walk = [&]( item_location loc ) {
        if( !loc ) {
            return;
        }
        ++total;
        const std::string uid = loc->get_var( "mp_uid", std::string() );
        if( uid.empty() || seen.find( uid ) != seen.end() ) {
            duplicates = true;
        }
        seen.insert( uid );
        for( item *child : loc->get_contents().all_items_top() ) {
            if( child != nullptr ) {
                walk( item_location( loc, child ) );
            }
        }
    };
    for( item *it : av->inv_dump() ) {
        if( it != nullptr ) {
            walk( av->is_wielding( *it ) ? av->get_wielded_item() : item_location( *av, it ) );
        }
    }
    const bool inherited = !stack_uid.empty() && stack_uid == half_uid;
    const bool ok = total >= 2 && !duplicates && !stack_uid.empty();
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "test uid split sid=%d total=%d unique=%d inherited=%d ok=%d\n",
                      in.sid, total, static_cast<int>( seen.size() ),
                      inherited ? 1 : 0, ok ? 1 : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "uid split ok=%d total=%d unique=%d",
                               ok ? 1 : 0, total, static_cast<int>( seen.size() ) ),
        static_cast<int>( m_info ) );
    av_send_status( in.sid );
    return true;
}

static bool mp_cmd_test_zones_verify( const netplay::intent_request &in )
{
    if( av_session_npc( in.sid ) == nullptr ) {
        return true;
    }
    const std::vector<zone_data> zones = mp_player_regular_zones();
    bool found = false;
    for( const zone_data &z : zones ) {
        if( z.get_type() == zone_type_id( "VEHICLE_PATROL" ) &&
            z.get_name() == "MP Autopilot Patrol" ) {
            found = true;
            break;
        }
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "test zones verify sid=%d found=%d regular=%d\n",
                      in.sid, found ? 1 : 0, static_cast<int>( zones.size() ) );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "zones verify found=%d", found ? 1 : 0 ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_grab( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr && in.args.size() >= 2 ) {
        mp_session_grab( in.sid, *av, in.args[0], in.args[1] );
        av_send_status( in.sid );
    }
    return true;
}

static bool mp_cmd_grab_test( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr ) {
        if( in.action == "grab_release" ) {
            mp_session_grab( in.sid, *av, 0, 0 );
        } else {
            const tripoint_bub_ms bench_pos =
                av->pos_bub() + tripoint_rel_ms( 1, 0, 0 );
            if( !get_map().has_furn( bench_pos ) ) {
                get_map().furn_set( bench_pos, furn_str_id( "f_bench" ) );
            }
            if( in.action == "test_grab_start" ) {
                mp_session_grab( in.sid, *av, 1, 0 );
            } else {
                mp_test_grab_drag( in.sid, *av );
            }
        }
        av_send_status( in.sid );
    }
    return true;
}

static bool mp_cmd_haul( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr ) {
        g->mp_anchor_map_on( *av, true );
        const std::size_t msg_before = Messages::generation();
        if( in.action == "haul_toggle" ) {
            av->toggle_hauling();
        } else if( in.action == "haul_here" ) {
            av->start_hauling( get_map().get_haulable_items( av->pos_bub() ) );
        } else if( in.action == "haul_stop" ) {
            av->stop_hauling();
        } else if( in.action == "autohaul_on" ) {
            av->start_autohaul();
        } else {
            av->stop_autohaul();
        }
        mp_forward_new_messages( in.sid, msg_before );
        av_send_status( in.sid );
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
    }
    return true;
}

static bool mp_cmd_smash( const netplay::intent_request &in )
{
    if( in.args.size() < 2 ) {
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const int dx = in.args[0];
    const int dy = in.args[1];
    if( std::abs( dx ) > 1 || std::abs( dy ) > 1 || ( dx == 0 && dy == 0 ) ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "You can't smash there." ),
            static_cast<int>( m_info ) );
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    const tripoint_bub_ms target = av->pos_bub() + tripoint_rel_ms( dx, dy, 0 );
    if( here.inbounds( target ) && mp_has_smash_target( here, target ) ) {
        host_smash_at( in.sid, *av, target );
    } else {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "There's nothing to smash there." ),
            static_cast<int>( m_info ) );
    }
    av_send_status( in.sid );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_reach_attack( const netplay::intent_request &in )
{
    if( in.args.size() < 2 ) {
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    const tripoint_bub_ms target = av->pos_bub() +
                                   tripoint_rel_ms( in.args[0], in.args[1], 0 );
    const item_location mp_weapon = av->get_wielded_item();
    const int mp_reach = mp_weapon ? mp_weapon->reach_range( *av ).first : 1;
    const int mp_dist = std::max( std::abs( in.args[0] ), std::abs( in.args[1] ) );
    Creature *mp_target_cr = here.inbounds( target ) ?
                             get_creature_tracker().creature_at( target ) : nullptr;
    if( !here.inbounds( target ) || mp_dist < 1 || mp_dist > mp_reach ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "Target out of reach." ),
            static_cast<int>( m_info ) );
    } else if( mp_target_cr == nullptr || !av->can_reach_attack( *mp_target_cr ) ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "There is nothing within reach." ),
            static_cast<int>( m_info ) );
    } else {
        const std::size_t msg_before = Messages::generation();
        av->reach_attack( target );
        av_mark_acted( in.sid );
        av_send_session_picture( in.sid, av->pos_bub(), av );
        mp_forward_new_messages( in.sid, msg_before );
    }
    av_send_status( in.sid );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_use_winch( const netplay::intent_request &in )
{
    if( in.args.size() < 2 ) {
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    const tripoint_bub_ms target = av->pos_bub() +
                                   tripoint_rel_ms( in.args[0], in.args[1], 0 );
    static const std::set<std::string> mp_winches = {
        "t_gates_mech_control", "t_gates_mech_control_lab",
        "t_gates_mech_control_lab_2"
    };
    const bool is_winch = here.inbounds( target ) &&
                          mp_winches.count( here.ter( target ).id().str() ) > 0;
    if( is_winch ) {
        const std::size_t msg_before = Messages::generation();
        gates::open_gate( target, *av );
        mp_forward_new_messages( in.sid, msg_before );
        av_mark_acted( in.sid );
        av_send_session_picture( in.sid, av->pos_bub(), av );
    } else {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "There is no winch there." ),
            static_cast<int>( m_info ) );
    }
    av_send_status( in.sid );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_butcher( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    const int dx = in.args.empty() ? 0 : in.args[0];
    const int dy = in.args.size() < 2 ? 0 : in.args[1];
    const int pick = in.args.size() < 3 ? 0 : in.args[2];
    if( std::abs( dx ) > 1 || std::abs( dy ) > 1 ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "You can't butcher there." ),
            static_cast<int>( m_info ) );
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
        return true;
    }
    const std::size_t msg_before = Messages::generation();
    host_butcher_at( in.sid, *av,
                     av->pos_bub() + tripoint_rel_ms( dx, dy, 0 ), pick );
    mp_forward_new_messages( in.sid, msg_before );
    av_send_status( in.sid );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_construct( const netplay::intent_request &in )
{
    if( in.data.empty() || in.args.size() < 2 ) {
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const construction_group_str_id group( in.data );
    if( !group.is_valid() ) {
        netplay::host_send_event_to_sid(
            in.sid, string_format( _( "Unknown construction \"%s\"." ), in.data ),
            static_cast<int>( m_info ) );
        return true;
    }
    const int dx = in.args[0];
    const int dy = in.args[1];
    if( std::abs( dx ) > 1 || std::abs( dy ) > 1 || ( dx == 0 && dy == 0 ) ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "You can't construct there." ), static_cast<int>( m_info ) );
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    const tripoint_bub_ms pnt = av->pos_bub() + tripoint_rel_ms( dx, dy, 0 );
    const std::size_t msg_before = Messages::generation();
    const bool con_ok = place_construction_at( group, *av, pnt );
    if( con_ok ) {
        av_mark_acted( in.sid );
        av_send_session_picture( in.sid, av->pos_bub(), av );
        av_construct_pending[in.sid] = pnt;
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test construct sid=%d group=%s at=%d,%d ok=%d partial=%d\n",
                      in.sid, in.data.c_str(), pnt.x(), pnt.y(), con_ok ? 1 : 0,
                      get_map().partial_con_at( pnt ) != nullptr ? 1 : 0 );
        std::fclose( f );
    }
    mp_forward_new_messages( in.sid, msg_before );
    av_send_status( in.sid );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_workout( const netplay::intent_request &in )
{
    if( in.args.size() < 2 ) {
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const int intensity = std::clamp( in.args[0], 1, 4 );
    const int minutes = std::clamp( in.args[1], 1, 24 * 60 );
    g->mp_anchor_map_on( *av, true );
    workout_activity_actor workout( av->pos_bub() );
    workout.configure( intensity, minutes * 1_minutes );
    av->assign_activity( workout );
    av_mark_acted( in.sid );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "workout start sid=%d intensity=%d minutes=%d\n",
                      in.sid, intensity, minutes );
        std::fclose( f );
    }
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_vehicle_parts( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr ) {
        g->mp_anchor_map_on( *av, true );
        if( in.action == "test_vehicle_parts" ) {
            const char *spawn = std::getenv( "DDA_MP_TEST_SPAWN_CAR" );
            if( spawn != nullptr && spawn[0] != '\0' ) {
                mp_test_spawn_car( *av, true );
            }
        }
        mp_send_vehicle_parts( in.sid, *av );
        // DDA MP v4.0a-298: push a fresh picture so the client receives the
        // full vehicle JSON (native veh_interact mirror) immediately.
        av_send_session_picture( in.sid, av->pos_bub(), av );
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
    }
    return true;
}

static bool mp_cmd_vehicle_repair( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    if( in.action == "test_vehicle_repair" ) {
        const char *spawn = std::getenv( "DDA_MP_TEST_SPAWN_CAR" );
        if( spawn != nullptr && spawn[0] != '\0' ) {
            mp_test_spawn_car( *av, true );
        }
    }
    int idx = in.args.empty() ? -1 : in.args[0];
    if( in.action == "test_vehicle_repair" ) {
        const optional_vpart_position vp = get_map().veh_at( av->pos_bub() );
        if( vp ) {
            vehicle &veh = vp->vehicle();
            for( int i = 0; i < veh.part_count(); ++i ) {
                if( veh.part( i ).damage() > 0 &&
                    veh.part( i ).is_repairable() ) {
                    idx = i;
                    break;
                }
            }
        }
    }
    mp_vehicle_repair( in.sid, *av, idx );
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_vehicle_refuel( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    if( in.action == "test_vehicle_refuel" ) {
        const char *spawn = std::getenv( "DDA_MP_TEST_SPAWN_CAR" );
        if( spawn != nullptr && spawn[0] != '\0' ) {
            mp_test_spawn_car( *av );
        }
    }
    const int want_part = in.args.empty() ? -1 : in.args[0];
    // The faucet test pre-fills the tank with water; do not add gasoline.
    const char *mp_faucet_env = std::getenv( "DDA_MP_TEST_FAUCET" );
    if( mp_faucet_env == nullptr || mp_faucet_env[0] == '\0' ) {
        mp_vehicle_refuel( in.sid, *av, want_part, in.data );
    }
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_test_cargo_pickup_list( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    map &here = get_map();
    const optional_vpart_position vp = here.veh_at( av->pos_bub() );
    if( !vp ) {
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "You are not in a vehicle." ), static_cast<int>( m_info ) );
        return true;
    }
    const std::optional<vpart_reference> cargo = vp->cargo();
    if( !cargo ) {
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "The vehicle has no cargo space." ),
            static_cast<int>( m_info ) );
        return true;
    }
    vehicle &veh = cargo->vehicle();
    const tripoint_bub_ms cargo_pos = veh.bub_part_pos( here, veh.part( cargo->part_index() ) );
    mp_send_pickup_listing( in.sid, *av, { cargo_pos } );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test cargo pickup list sid=%d pos=%d,%d part=%d\n",
                      in.sid, cargo_pos.x(), cargo_pos.y(),
                      static_cast<int>( cargo->part_index() ) );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_test_cargo_pickup_verify( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    map &here = get_map();
    const optional_vpart_position vp = here.veh_at( av->pos_bub() );
    int left = 0;
    int part = -1;
    if( vp ) {
        if( const std::optional<vpart_reference> cargo = vp->cargo() ) {
            vehicle &veh = cargo->vehicle();
            part = static_cast<int>( cargo->part_index() );
            for( const item &it : veh.get_items( veh.part( part ) ) ) {
                if( it.typeId() == itype_id( "rock" ) ) {
                    left += it.count_by_charges() ? it.charges : it.count();
                }
            }
        }
    }
    const int taken = av->charges_of( itype_id( "rock" ) );
    const char *want_env = std::getenv( "DDA_MP_TEST_CARGO_TAKE" );
    const int want = want_env != nullptr ? std::max( 1, std::atoi( want_env ) ) : 2;
    const char *total_env = std::getenv( "DDA_MP_TEST_CARGO_TOTAL" );
    const int total = total_env != nullptr ?
                      std::max( 1, std::atoi( total_env ) ) : 5;
    const int ok = taken == want && left == total - want ? 1 : 0;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "test cargo pickup verify sid=%d part=%d taken=%d left=%d "
                      "want=%d ok=%d\n",
                      in.sid, part, taken, left, want, ok );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_test_vehicle_utility( const netplay::intent_request &in )
{
    // DDA MP v4.0a-324: runtime exercise of the washer/dishwasher callbacks on
    // the session avatar (the menu rows themselves are already safe actions).
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    map &here = get_map();
    const optional_vpart_position vp = here.veh_at( av->pos_bub() );
    if( !vp ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "You are not in a vehicle." ),
            static_cast<int>( m_info ) );
        return true;
    }
    vehicle &veh = vp->vehicle();
    int wm = -1;
    int dw = -1;
    int planter = -1;
    for( int i = 0; i < veh.part_count(); ++i ) {
        if( veh.part( i ).info().has_flag( "WASHING_MACHINE" ) ) {
            wm = i;
        } else if( veh.part( i ).info().has_flag( "DISHWASHER" ) ) {
            dw = i;
        } else if( veh.part( i ).info().has_flag( "PLANTER" ) ) {
            planter = i;
        }
    }
    g->mp_anchor_map_on( *av, true );
    const std::size_t msg_before = Messages::generation();
    {
        mp_quiet_remote_data quiet;
        mp_player_character_scope scope( *av );
        if( wm >= 0 ) {
            veh.use_washing_machine( here, wm );
        }
        if( dw >= 0 ) {
            veh.use_dishwasher( here, dw );
        }
        if( planter >= 0 ) {
            veh.reload_seeds( &here, veh.bub_part_pos( here, planter ) );
        }
    }
    int seed_count = 0;
    for( int i = 0; i < veh.part_count(); ++i ) {
        for( const item &it : veh.get_items( veh.part( i ) ) ) {
            if( it.typeId() == itype_id( "seed_wheat" ) ) {
                seed_count += it.count_by_charges() ? it.charges : it.count();
            }
        }
    }
    int ground_seeds = 0;
    const tripoint_bub_ms planter_pos = planter >= 0 ?
                                        veh.bub_part_pos( here, planter ) : av->pos_bub();
    for( const item &it : here.i_at( planter_pos ) ) {
        if( it.typeId() == itype_id( "seed_wheat" ) ) {
            ground_seeds += it.count_by_charges() ? it.charges : it.count();
        }
    }
    mp_ctrl_log( string_format(
                     "test utility sid=%d wm=%d/%d dw=%d/%d planter=%d seeds=%d ground=%d",
                     in.sid,
                     wm, wm >= 0 && veh.part( wm ).enabled ? 1 : 0,
                     dw, dw >= 0 && veh.part( dw ).enabled ? 1 : 0,
                     planter, seed_count, ground_seeds ) );
    netplay::host_forward_new_messages( in.sid, msg_before );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_manifest_check( const netplay::intent_request &in )
{
    // DDA MP v4.0a-326: after loading the host's mod packs the client reports
    // its manifest hash. A mismatch means different mod versions/data.
    const std::string host_hash = netplay::data_manifest_hash();
    const bool ok = !in.data.empty() && in.data == host_hash;
    mp_ctrl_log( string_format( "manifest check sid=%d ok=%d client=%s host=%s",
                                in.sid, ok ? 1 : 0, in.data.c_str(), host_hash.c_str() ) );
    if( !ok ) {
        netplay::host_kick_session(
            in.sid, netplay::fork_text(
                "Data manifest mismatch; host and client loaded different mod data." ) );
    } else {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "Data manifest OK." ), static_cast<int>( m_info ) );
    }
    return true;
}

static bool mp_cmd_test_prompt_chain( const netplay::intent_request &in )
{
    // DDA MP v4.0a-329 test: two bridged prompts back to back.
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test prompt chain start sid=%d owner=%d\n",
                      in.sid, netplay::host_prompt_owner() );
        std::fclose( f );
    }
    uilist menu;
    menu.text = netplay::fork_text( "Chain step 1" );
    menu.addentry( 0, true, 0, "zero" );
    menu.addentry( 1, true, 0, "one" );
    menu.query();
    const int choice = menu.ret;
    int value = 0;
    const bool ok = query_int( value, true, netplay::fork_text( "Chain step 2" ) );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test prompt chain sid=%d choice=%d ok=%d value=%d\n",
                      in.sid, choice, ok ? 1 : 0, value );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "prompt chain choice=%d ok=%d value=%d",
                               choice, ok ? 1 : 0, value ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_test_direction_prompt( const netplay::intent_request &in )
{
    // DDA MP v4.0a-332 test: the host asks for a direction and the client's
    // choose_direction answer comes back through the prompt bridge.
    const std::optional<tripoint_rel_ms> dir =
        choose_direction( netplay::fork_text( "Test direction" ), false );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test direction prompt sid=%d ok=%d dx=%d dy=%d dz=%d\n",
                      in.sid, dir ? 1 : 0, dir ? dir->x() : 0,
                      dir ? dir->y() : 0, dir ? dir->z() : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "direction prompt ok=%d dx=%d dy=%d",
                               dir ? 1 : 0, dir ? dir->x() : 0, dir ? dir->y() : 0 ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_test_tiedown_verify( const netplay::intent_request &in )
{
    // DDA MP v4.0a-333 test: the tiedown callback stores the bench on the part.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    map &here = get_map();
    int part = -1;
    bool stored = false;
    const optional_vpart_position vp = here.veh_at( av->pos_bub() );
    if( vp ) {
        for( int i = 0; i < vp->vehicle().part_count(); ++i ) {
            if( vp->vehicle().part( i ).info().has_flag( "FURNITURE_TIEDOWN" ) ) {
                part = i;
                stored = !vp->vehicle().part( i ).get_base()
                         .get_var( "tied_down_furniture", std::string() ).empty();
                break;
            }
        }
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test tiedown verify sid=%d part=%d stored=%d\n",
                      in.sid, part, stored ? 1 : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "tiedown verify part=%d stored=%d", part, stored ? 1 : 0 ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_test_harness_verify( const netplay::intent_request &in )
{
    // DDA MP v4.0a-334 test: the horse stands on the yoke tile and is harnessed.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    map &here = get_map();
    int part = -1;
    bool harnessed = false;
    bool on_part = false;
    const optional_vpart_position vp = here.veh_at( av->pos_bub() );
    if( vp ) {
        for( int i = 0; i < vp->vehicle().part_count(); ++i ) {
            if( vp->vehicle().part( i ).info().has_flag( "ANIMAL_CTRL" ) ) {
                part = i;
                const tripoint_bub_ms p = vp->vehicle().bub_part_pos( here, i );
                const monster *mon =
                    get_creature_tracker().creature_at<monster>( p );
                on_part = mon != nullptr;
                harnessed = mon != nullptr &&
                            mon->has_effect( efftype_id( "harnessed" ) );
                break;
            }
        }
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test harness verify sid=%d part=%d on_part=%d harnessed=%d\n",
                      in.sid, part, on_part ? 1 : 0, harnessed ? 1 : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "harness verify part=%d on_part=%d harnessed=%d",
                               part, on_part ? 1 : 0, harnessed ? 1 : 0 ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_test_capture_verify( const netplay::intent_request &in )
{
    // DDA MP v4.0a-335 test: the stall base carries the captured monster.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    map &here = get_map();
    int part = -1;
    bool contained = false;
    bool animal_flag = false;
    const optional_vpart_position vp = here.veh_at( av->pos_bub() );
    if( vp ) {
        for( int i = 0; i < vp->vehicle().part_count(); ++i ) {
            if( vp->vehicle().part( i ).info().has_flag( "CAPTURE_MONSTER_VEH" ) ) {
                part = i;
                const vehicle_part &vp_part = vp->vehicle().part( i );
                contained = !vp_part.get_base()
                            .get_var( "contained_name", std::string() ).empty();
                animal_flag = vp_part.has_flag( vp_flag::animal_flag );
                break;
            }
        }
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test capture verify sid=%d part=%d contained=%d animal=%d\n",
                      in.sid, part, contained ? 1 : 0, animal_flag ? 1 : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "capture verify part=%d contained=%d animal=%d",
                               part, contained ? 1 : 0, animal_flag ? 1 : 0 ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_test_bikerack_verify( const netplay::intent_request &in )
{
    // DDA MP v4.0a-335 test: the rack action starts the racking activity and
    // the completed merge sets the carrying flag on the rack part.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    map &here = get_map();
    g->mp_anchor_map_on( *av, true );
    int part = -1;
    bool started = false;
    bool racked = false;
    const optional_vpart_position vp = here.veh_at( av->pos_bub() );
    if( vp ) {
        for( int i = 0; i < vp->vehicle().part_count(); ++i ) {
            if( vp->vehicle().part( i ).info().has_flag( "BIKE_RACK_VEH" ) ) {
                part = i;
                break;
            }
        }
    }
    if( av->activity && av->activity.id() == activity_id( "ACT_BIKERACK_RACKING" ) ) {
        started = true;
        // Shortcut the five-minute activity for the regression run.
        av->activity.moves_left = 1;
        for( int guard = 0; guard < 5 && av->activity; ++guard ) {
            av->set_moves( 1000 );
            av->process_activity();
        }
    }
    int carrying_parts = 0;
    if( vp ) {
        for( int i = 0; i < vp->vehicle().part_count(); ++i ) {
            if( vp->vehicle().part( i ).has_flag( vp_flag::carrying_flag ) ) {
                ++carrying_parts;
            }
        }
    }
    if( vp && part >= 0 ) {
        racked = vp->vehicle().part( part ).has_flag( vp_flag::carrying_flag );
    }
    const int activity_left = av->activity ? av->activity.moves_left : -1;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test bikerack verify sid=%d rack=%d started=%d racked=%d "
                      "carrying=%d activity_left=%d parts=%d\n",
                      in.sid, part, started ? 1 : 0, racked ? 1 : 0,
                      carrying_parts, activity_left, vp ? vp->vehicle().part_count() : -1 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "bikerack verify rack=%d started=%d racked=%d",
                               part, started ? 1 : 0, racked ? 1 : 0 ),
        static_cast<int>( m_info ) );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_test_pet_verify( const netplay::intent_request &in )
{
    // DDA MP v4.0a-336 test: the pet menu's Mount row put the avatar on the
    // horse's tile and marked the avatar as mounted.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    bool mounted = false;
    if( mp_test_pet_ready ) {
        mounted = av->is_mounted() && av->mounted_creature != nullptr &&
                  av->pos_bub() == mp_test_pet_horse_pos;
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test pet verify sid=%d mounted=%d av=%d,%d horse=%d,%d\n",
                      in.sid, mounted ? 1 : 0, av->pos_bub().x(), av->pos_bub().y(),
                      mp_test_pet_horse_pos.x(), mp_test_pet_horse_pos.y() );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "pet verify mounted=%d", mounted ? 1 : 0 ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_test_item_menu_verify( const netplay::intent_request &in )
{
    // DDA MP v4.0a-338 test: the native item menu's favorite action reached
    // the host and toggled the wielded item with the same uid.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const item_location wielded = av->get_wielded_item();
    const bool ok = wielded && !in.data.empty() &&
                    wielded->get_var( "mp_uid", std::string() ) == in.data &&
                    wielded->is_favorite;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test item menu verify sid=%d uid=%s ok=%d\n",
                      in.sid, in.data.c_str(), ok ? 1 : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "item menu verify ok=%d", ok ? 1 : 0 ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_test_npc_verify( const netplay::intent_request &in )
{
    // DDA MP v4.0a-339 test: the NPC menu's Swap positions row moved both.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    bool swapped = false;
    if( mp_test_npc_ready ) {
        const npc *other = get_creature_tracker().creature_at<npc>(
                               mp_test_npc_avatar_pos );
        swapped = other != nullptr && av->pos_bub() == mp_test_npc_pos;
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test npc verify sid=%d swapped=%d av=%d,%d npc=%d,%d\n",
                      in.sid, swapped ? 1 : 0, av->pos_bub().x(), av->pos_bub().y(),
                      mp_test_npc_pos.x(), mp_test_npc_pos.y() );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "npc verify swapped=%d", swapped ? 1 : 0 ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_trade_native( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.args.size() < 2 ) {
        return true;
    }
    const int dx = in.args[0];
    const int dy = in.args[1];
    if( std::abs( dx ) > 1 || std::abs( dy ) > 1 ) {
        return true;
    }
    map &here = get_map();
    const tripoint_bub_ms p = av->pos_bub() + tripoint_rel_ms( dx, dy, 0 );
    npc *who = get_creature_tracker().creature_at<npc>( p );
    if( who == nullptr || who->get_unique_id().rfind( "netplay_avatar:", 0 ) == 0 ||
        !who->is_friendly( *av ) ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "There is no trader there." ), static_cast<int>( m_info ) );
        return true;
    }
    netplay::host_send_native_trade( in.sid, *who, 0 );
    mp_ctrl_log( string_format( "trade native sid=%d dx=%d dy=%d npc=%s",
                                in.sid, dx, dy, who->get_name().c_str() ) );
    return true;
}

static npc *mp_trade_adjacent_npc( npc &av, int dx, int dy )
{
    if( std::abs( dx ) > 1 || std::abs( dy ) > 1 ) {
        return nullptr;
    }
    const tripoint_bub_ms p = av.pos_bub() + tripoint_rel_ms( dx, dy, 0 );
    npc *who = get_creature_tracker().creature_at<npc>( p );
    if( who == nullptr || who == &av ||
        who->get_unique_id().rfind( "netplay_avatar:", 0 ) == 0 ) {
        return nullptr;
    }
    return who;
}

static npc *mp_trade_find_npc( npc &av, int &dx, int &dy )
{
    for( const tripoint_bub_ms &p : closest_points_first( av.pos_bub(), 3 ) ) {
        npc *cand = get_creature_tracker().creature_at<npc>( p );
        if( cand == nullptr || cand == &av ||
            cand->get_unique_id().rfind( "netplay_avatar:", 0 ) == 0 ||
            !cand->is_friendly( av ) || cand->is_enemy() ) {
            continue;
        }
        dx = cand->pos_bub().x() - av.pos_bub().x();
        dy = cand->pos_bub().y() - av.pos_bub().y();
        return cand;
    }
    return nullptr;
}

static npc *mp_trade_find_shopkeeper_near( npc &av, int radius )
{
    for( const tripoint_bub_ms &p : closest_points_first( av.pos_bub(), radius ) ) {
        npc *cand = get_creature_tracker().creature_at<npc>( p );
        if( cand == nullptr || cand == &av || !cand->is_shopkeeper() ||
            cand->get_unique_id().rfind( "netplay_avatar:", 0 ) == 0 ) {
            continue;
        }
        return cand;
    }
    return nullptr;
}

static npc *mp_trade_bring_shopkeeper_near( npc &av )
{
    npc *target = nullptr;
    for( npc &guy : g->all_npcs() ) {
        if( &guy == &av || guy.is_dead() || !guy.is_shopkeeper() ||
            guy.get_unique_id().rfind( "netplay_avatar:", 0 ) == 0 ) {
            continue;
        }
        target = &guy;
        break;
    }
    if( target == nullptr ) {
        return nullptr;
    }
    map &here = get_map();
    for( const tripoint_bub_ms &p : closest_points_first( av.pos_bub(), 1 ) ) {
        if( p == av.pos_bub() || !here.inbounds( p ) || here.impassable( p ) ||
            get_creature_tracker().creature_at( p ) != nullptr ) {
            continue;
        }
        target->setpos( here, p );
        target->remove_effect( efftype_id( "sleep" ) );
        g->load_npcs();
        return target;
    }
    return nullptr;
}

static npc *mp_trade_bring_npc_near( npc &av )
{
    npc *target = nullptr;
    for( npc &guy : g->all_npcs() ) {
        if( &guy == &av || guy.is_dead() ||
            guy.get_unique_id().rfind( "netplay_avatar:", 0 ) == 0 ) {
            continue;
        }
        target = &guy;
        break;
    }
    if( target == nullptr ) {
        return nullptr;
    }
    map &here = get_map();
    for( const tripoint_bub_ms &p : closest_points_first( av.pos_bub(), 1 ) ) {
        if( p == av.pos_bub() || !here.inbounds( p ) || here.impassable( p ) ||
            get_creature_tracker().creature_at( p ) != nullptr ) {
            continue;
        }
        target->setpos( here, p );
        target->set_attitude( NPCATT_FOLLOW );
        target->op_of_u.trust = 10;
        target->remove_effect( efftype_id( "sleep" ) );
        g->load_npcs();
        return target;
    }
    return nullptr;
}

static item_location mp_trade_test_drop( const tripoint_bub_ms &p, const itype_id &id,
        const faction_id &owner )
{
    map &here = get_map();
    item it( id, calendar::turn );
    it.set_owner( owner );
    it.set_var( "mp_trade_test", "1" );
    item &added = here.add_item_or_charges( p, it, false );
    return item_location( map_cursor( here.get_abs( p ) ), &added );
}

static bool mp_cmd_test_trade_remote_setup( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.args.empty() ) {
        return true;
    }
    const int mode = in.args[0];
    static std::map<int, int> mp_trade_remote_setup_done;
    if( mp_trade_remote_setup_done[in.sid] == mode + 1 ) {
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "trade remote setup ok=1" ), static_cast<int>( m_info ) );
        return true;
    }
    // Move a hub NPC next to the avatar and make it friendly, mirroring the
    // existing DDA_MP_TEST_NPC fixture without moving the avatar. The remote
    // trade test uses the real shopkeeper, which must stay a non-ally for the
    // shop-zone lists.
    const bool remote_test = std::getenv( "DDA_MP_TEST_TRADE_REMOTE" ) != nullptr;
    if( remote_test ) {
        mp_trade_bring_shopkeeper_near( *av );
    } else {
        mp_trade_bring_npc_near( *av );
    }
    // The host may not have run a world turn since the client joined, so the
    // hub NPCs can still be only in the overmap buffer.
    g->mp_anchor_map_on( *av, true );
    g->load_npcs();
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "trade remote setup probe av=%d,%d host=%d,%d\n",
                      av->pos_abs().x(), av->pos_abs().y(),
                      get_avatar().pos_abs().x(), get_avatar().pos_abs().y() );
        for( npc *n : g->get_npcs_if( []( const npc & ) {
        return true;
        } ) ) {
            std::fprintf( f,
                          "trade remote npc id=%d pos=%d,%d shop=%d friendly=%d\n",
                          n->getID().get_value(), n->pos_abs().x(), n->pos_abs().y(),
                          n->is_shopkeeper() ? 1 : 0,
                          n->is_friendly( *av ) ? 1 : 0 );
        }
        std::fclose( f );
    }
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    npc *who = nullptr;
    if( remote_test ) {
        who = mp_trade_find_shopkeeper_near( *av, 2 );
        if( who == nullptr ) {
            who = mp_trade_find_shopkeeper_near( *av, 3 );
        }
    } else {
        who = mp_trade_adjacent_npc( *av, 1, 1 );
        if( who == nullptr ) {
            int dx = 0;
            int dy = 0;
            who = mp_trade_find_npc( *av, dx, dy );
            if( who != nullptr ) {
                // Make the client's fixed (+1,+1) trade target exact even when
                // the hub NPC spawned a couple of tiles away.
                map &here = get_map();
                const tripoint_bub_ms dest =
                    who->pos_bub() + tripoint_rel_ms( -1, -1, 0 );
                if( here.inbounds( dest ) && !here.impassable( dest ) &&
                    get_creature_tracker().creature_at( dest ) == nullptr ) {
                    av->setpos( here, dest, false );
                }
            }
        }
    }
    if( who == nullptr ) {
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "trade remote setup: no trader." ),
            static_cast<int>( m_bad ) );
        return true;
    }
    if( remote_test ) {
        // The synthetic shopkeeper is not an ally; give the trade test the
        // same opening credit and cash the friendly fixture normally has.
        who->op_of_u.owed = std::max( who->op_of_u.owed, 100000 );
        who->cash = std::max( who->cash, 1000000 );
    }
    map &here = get_map();
    bool ok = false;
    if( mode == 0 ) {
        // Player ground item, offered to the trader.
        mp_trade_test_drop( av->pos_bub(), itype_id( "knife_combat" ), your_fac );
        ok = true;
    } else if( mode == 1 ) {
        // Trader ground/shop-zone item, bought by the player. Put it on a
        // point the fallback loot zone actually covers.
        add_fallback_zone( *who );
        tripoint_bub_ms drop = who->pos_bub();
        zone_manager &zmgr = zone_manager::get_manager();
        const std::unordered_set<tripoint_bub_ms> pts =
            zmgr.get_point_set_loot( who->pos_abs(), PICKUP_RANGE, who->get_fac_id() );
        if( !pts.empty() ) {
            drop = *pts.begin();
        }
        mp_trade_test_drop( drop, itype_id( "bandages" ), who->get_fac_id() );
        ok = true;
    } else if( mode == 2 ) {
        // Player-owned vehicle cargo item, offered to the trader.
        vehicle *veh = nullptr;
        for( const wrapped_vehicle &wv : here.get_vehicles() ) {
            if( wv.v != nullptr && wv.v->owner == your_fac ) {
                veh = wv.v;
                break;
            }
        }
        if( veh == nullptr ) {
            for( const tripoint_bub_ms &p : closest_points_first( av->pos_bub(), 4 ) ) {
                if( !here.inbounds( p ) || here.veh_at( p ) || here.impassable( p ) ) {
                    continue;
                }
                veh = here.add_vehicle( vproto_id( "golf_cart" ), p, 0_degrees, 0,
                                        veh_spawn_status::PRISTINE, false, true );
                if( veh != nullptr ) {
                    veh->owner = your_fac;
                    break;
                }
            }
        }
        if( veh != nullptr ) {
            vehicle_part *cargo_part = nullptr;
            for( const vpart_reference &vpr : veh->get_any_parts( VPFLAG_CARGO ) ) {
                cargo_part = &vpr.part();
                break;
            }
            if( cargo_part != nullptr ) {
                item it( itype_id( "flashlight" ), calendar::turn );
                it.set_owner( your_fac );
                it.set_var( "mp_trade_test", "1" );
                ok = veh->add_item( here, *cargo_part, it ).has_value();
            }
        }
    }
    if( ok ) {
        mp_trade_remote_setup_done[in.sid] = mode + 1;
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test trade remote setup sid=%d mode=%d ok=%d\n",
                      in.sid, mode, ok ? 1 : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "trade remote setup ok=%d", ok ? 1 : 0 ),
        static_cast<int>( ok ? m_info : m_bad ) );
    if( ok && remote_test ) {
        netplay::host_send_native_trade( in.sid, *who, 0 );
    }
    return true;
}

static bool mp_cmd_test_trade_remote_verify( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.args.size() < 3 ) {
        return true;
    }
    npc *who = mp_trade_adjacent_npc( *av, in.args[0], in.args[1] );
    if( who == nullptr && std::getenv( "DDA_MP_TEST_TRADE_REMOTE" ) != nullptr ) {
        who = mp_trade_find_shopkeeper_near( *av, 3 );
    }
    const int mode = in.args[2];
    const std::string &uid = in.data;
    const bool on_avatar = uid.empty() ? false :
                           static_cast<bool>( mp_find_character_uid( *av, uid ) );
    const bool on_npc = uid.empty() || who == nullptr ? false :
                        static_cast<bool>( mp_find_character_uid( *who, uid ) );
    const bool remote_player = uid.empty() || who == nullptr ? false :
                               static_cast<bool>( mp_find_trade_remote_uid(
                                       *av, *who, false, uid ) );
    const bool remote_trader = uid.empty() || who == nullptr ? false :
                               static_cast<bool>( mp_find_trade_remote_uid(
                                       *av, *who, true, uid ) );
    const bool sold = mode == 0 || mode == 2;
    const bool ok = sold ? ( !on_avatar && ( on_npc || remote_trader ) )
                     : ( on_avatar && !remote_trader );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "test trade remote verify sid=%d mode=%d uid=%s avatar=%d npc=%d "
                      "rp=%d rt=%d ok=%d\n",
                      in.sid, mode, uid.c_str(), on_avatar ? 1 : 0, on_npc ? 1 : 0,
                      remote_player ? 1 : 0, remote_trader ? 1 : 0, ok ? 1 : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "trade remote verify ok=%d", ok ? 1 : 0 ),
        static_cast<int>( ok ? m_info : m_bad ) );
    return true;
}

static bool mp_cmd_trade_commit( const netplay::intent_request &in )
{
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "trade commit rx sid=%d data=%d pending=%d json=%s\n",
                      in.sid, static_cast<int>( in.data.size() ),
                      static_cast<int>( av_trade_pending.count( in.sid ) ),
                      in.data.c_str() );
        std::fclose( f );
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.data.empty() ) {
        return true;
    }
    // The session avatar is an npc, but it is the player on this side of the
    // trade. Relationship checks / price rules must see it as get_player_character.
    mp_player_character_scope player_scope( *av );
    const auto pending = av_trade_pending.find( in.sid );
    if( pending == av_trade_pending.end() ) {
        return true;
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "trade commit pending npc=%lld cost=%d\n",
                      static_cast<long long>( pending->second.first.get_value() ),
                      pending->second.second );
        std::fclose( f );
    }
    npc *who = nullptr;
    for( npc &guy : g->all_npcs() ) {
        if( guy.getID() == pending->second.first ) {
            who = &guy;
            break;
        }
    }
    const bool mp_remote_trade_test =
        std::getenv( "DDA_MP_TEST_TRADE_REMOTE" ) != nullptr;
    if( who == nullptr || ( !mp_remote_trade_test && !who->is_friendly( *av ) ) ||
        rl_dist( who->pos_bub(), av->pos_bub() ) > 2 ) {
        mp_ctrl_log( string_format( "trade commit rejected sid=%d who=%d friendly=%d dist=%d",
                                    in.sid, who != nullptr ? 1 : 0,
                                    who != nullptr && who->is_friendly( *av ) ? 1 : 0,
                                    who != nullptr ? rl_dist( who->pos_bub(), av->pos_bub() ) : -1 ) );
        av_trade_pending.erase( pending );
        return true;
    }
    int dx = 0;
    int dy = 0;
    int delta_bank = 0;
    trade_ui::select_t items_you;
    trade_ui::select_t items_trader;
    std::string error;
    try {
        JsonValue jv = json_loader::from_string( in.data );
        JsonObject root = jv.get_object();
        dx = root.get_int( "dx" );
        dy = root.get_int( "dy" );
        const int sent_cost = root.get_int( "cost" );
        ( void )sent_cost;
        if( root.has_int( "delta_bank" ) ) {
            delta_bank = root.get_int( "delta_bank" );
        }
        const auto build = [&]( JsonArray arr, Character & owner,
                                trade_ui::select_t & out ) {
            for( JsonObject e : arr ) {
                const std::string uid = e.get_string( "uid" );
                int count = e.get_int( "count" );
                item_location loc = mp_find_character_uid( owner, uid );
                if( !loc ) {
                    loc = mp_find_trade_remote_uid( *av, *who, &owner == who, uid );
                }
                if( !loc ) {
                    error = string_format( "item %s not found", uid.c_str() );
                    return false;
                }
                const int avail = loc->count_by_charges() ? loc->charges : loc->count();
                count = std::clamp( count, 1, std::max( 1, avail ) );
                out.emplace_back( loc, count );
            }
            return true;
        };
        if( !build( root.get_array( "you" ), *av, items_you ) ||
            !build( root.get_array( "trader" ), *who, items_trader ) ) {
            netplay::host_send_event_to_sid( in.sid, error, static_cast<int>( m_info ) );
            av_trade_pending.erase( pending );
            return true;
        }
        // The client is not trusted with an unbounded cash transfer.
        delta_bank = std::clamp( delta_bank, -std::max( 0, who->cash ),
                                 std::max( 0, av->cash ) );
        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
            std::fprintf( f, "trade commit built you=%d trader=%d\n",
                          static_cast<int>( items_you.size() ),
                          static_cast<int>( items_trader.size() ) );
            std::fclose( f );
        }
    } catch( const std::exception &e ) {
        av_trade_pending.erase( pending );
        mp_ctrl_log( string_format( "trade commit parse error: %s", e.what() ) );
        return true;
    } catch( ... ) {
        av_trade_pending.erase( pending );
        return true;
    }
    if( items_you.empty() && items_trader.empty() ) {
        av_trade_pending.erase( pending );
        return true;
    }
    int value_you = 0;
    for( const trade_ui::entry_t &e : items_you ) {
        const int price = npc_trading::trading_price_player_sells( *av, *who, e );
        if( price < 0 ) {
            netplay::host_send_event_to_sid(
                in.sid, _( "The trader no longer wants that item." ),
                static_cast<int>( m_info ) );
            av_trade_pending.erase( pending );
            return true;
        }
        value_you += price;
    }
    int value_trader = 0;
    for( const trade_ui::entry_t &e : items_trader ) {
        const int price = npc_trading::trading_price_player_buys( *av, *who, e );
        if( price < 0 ) {
            netplay::host_send_event_to_sid(
                in.sid, _( "The trader no longer sells that item." ),
                static_cast<int>( m_info ) );
            av_trade_pending.erase( pending );
            return true;
        }
        value_trader += price;
    }
    const int balance = pending->second.second + value_you - value_trader + delta_bank;
    if( !npc_trading::npc_will_accept_trade( *who, *av, balance ) ) {
        mp_ctrl_log( string_format( "trade commit reject balance=%d", balance ) );
        netplay::host_send_event_to_sid(
            in.sid, _( "You'll need to offer me more than that." ),
            static_cast<int>( m_info ) );
        av_trade_pending.erase( pending );
        return true;
    }
    if( !npc_trading::npc_can_fit_items( *who, items_you ) ) {
        mp_ctrl_log( string_format( "trade commit reject fit you=%d",
                                    static_cast<int>( items_you.size() ) ) );
        netplay::host_send_event_to_sid(
            in.sid, _( "The trader cannot accept those items." ),
            static_cast<int>( m_info ) );
        av_trade_pending.erase( pending );
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    const std::size_t msg_before = Messages::generation();
    trade_ui::trade_result_t result;
    result.traded = true;
    result.balance = balance;
    result.delta_bank = delta_bank;
    result.value_you = value_you;
    result.value_trader = value_trader;
    result.items_you = std::move( items_you );
    result.items_trader = std::move( items_trader );
    const bool ok = npc_trading::apply_trade( *who, *av, result );
    mp_forward_new_messages( in.sid, msg_before );
    mp_ctrl_log( string_format(
                     "trade commit sid=%d dx=%d dy=%d you=%d trader=%d value=%d/%d "
                     "balance=%d ok=%d", in.sid, dx, dy,
                     static_cast<int>( result.items_you.size() ),
                     static_cast<int>( result.items_trader.size() ),
                     value_you, value_trader, balance, ok ? 1 : 0 ) );
    av_trade_pending.erase( pending );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

/* DDA MP v4.0a-343 test: put distinctive values on every client-visible
 * character fact, push the mirror, and log the authoritative host side. */
static void mp_log_char_parity( int sid, const Character &who, const char *tag )
{
    const bodypart_id arm( "arm_l" );
    const SkillLevel &fab = who.get_skill_level_object( skill_id( "fabrication" ) );
    const recipe_id wp( "water_purifier" );
    const bool knows_wp = wp.is_valid() && who.knows_recipe( &wp.obj() );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "test char %s sid=%d arm_l=%d/%d hp=%d pain=%d morale=%d "
                      "focus=%d fab=%d/%d recipes=%d wp=%d book=%d\n",
                      tag, sid, who.get_part_hp_cur( arm ), who.get_part_hp_max( arm ),
                      who.get_hp(), who.get_pain(), who.get_morale_level(),
                      who.get_focus(), fab.level(), fab.exercise( true ),
                      static_cast<int>( who.get_learned_recipes().size() ),
                      knows_wp ? 1 : 0,
                      who.has_identified( itype_id( "manual_electronics" ) ) ? 1 : 0 );
        std::fclose( f );
    }
}

static bool mp_cmd_test_char_parity_prep( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const bodypart_id arm( "arm_l" );
    av->set_focus( 77 );
    av->clear_morale();
    av->add_morale( morale_type( "morale_chat" ), 15, 15, 1_hours, 30_minutes, true );
    av->set_part_hp_cur( arm, std::max( 1, av->get_part_hp_max( arm ) / 3 ) );
    av->mod_pain( 12 );
    SkillLevel &fab = av->get_skill_level_object( skill_id( "fabrication" ) );
    fab.level( 3 );
    fab.set_exercise( 4567, true );
    const recipe_id wp( "water_purifier" );
    if( wp.is_valid() ) {
        av->learn_recipe( &wp.obj(), true );
    }
    mp_log_char_parity( in.sid, *av, "host-prep" );
    av_send_status( in.sid );
    mp_log_char_parity( in.sid, *av, "host-sent" );
    return true;
}

static bool mp_cmd_test_char_parity_identify( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const item book( itype_id( "manual_electronics" ) );
    av->identify( book );
    mp_log_char_parity( in.sid, *av, "host-identified" );
    av_send_status( in.sid );
    return true;
}

static bool mp_cmd_test_char_parity_verify( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr ) {
        mp_log_char_parity( in.sid, *av, "host-verify" );
    }
    return true;
}

static bool mp_cmd_test_trade_verify( const netplay::intent_request &in )
{
    // DDA MP v4.0a-341 test: the traded item left the avatar and now lives in
    // some NPC inventory.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.data.empty() ) {
        return true;
    }
    const bool on_avatar = static_cast<bool>( mp_find_character_uid( *av, in.data ) );
    bool on_npc = false;
    for( npc &guy : g->all_npcs() ) {
        if( &guy != av && mp_find_character_uid( guy, in.data ) ) {
            on_npc = true;
            break;
        }
    }
    const bool ok = !on_avatar && on_npc;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test trade verify sid=%d uid=%s ok=%d av=%d npc=%d\n",
                      in.sid, in.data.c_str(), ok ? 1 : 0,
                      on_avatar ? 1 : 0, on_npc ? 1 : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "trade verify ok=%d", ok ? 1 : 0 ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_test_trade_buy_verify( const netplay::intent_request &in )
{
    // DDA MP v4.0a-349 test: a bought item must be on the session avatar, not
    // on the trader and not on the host player.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.data.empty() ) {
        return true;
    }
    const bool on_avatar = static_cast<bool>( mp_find_character_uid( *av, in.data ) );
    bool on_npc = false;
    for( npc &guy : g->all_npcs() ) {
        if( &guy != av && mp_find_character_uid( guy, in.data ) ) {
            on_npc = true;
            break;
        }
    }
    const bool on_host = static_cast<bool>( mp_find_character_uid( get_avatar(), in.data ) );
    const bool ok = on_avatar && !on_npc && !on_host;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test trade buy verify sid=%d uid=%s ok=%d av=%d npc=%d host=%d\n",
                      in.sid, in.data.c_str(), ok ? 1 : 0, on_avatar ? 1 : 0,
                      on_npc ? 1 : 0, on_host ? 1 : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "trade buy verify ok=%d", ok ? 1 : 0 ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_test_mission_rebind( const netplay::intent_request &in )
{
    // DDA MP v4.0a-357 test: missions are keyed by the avatar's character id,
    // not by the transport sid, and a reconnect rebuilds the journal from the
    // engine's active assignments. Simulate both without a real reconnect.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    mission *m = nullptr;
    for( mission *cand : mission::get_all_active() ) {
        if( cand != nullptr && cand->get_assigned_player_id() == av->getID() ) {
            m = cand;
            break;
        }
    }
    bool created = false;
    if( m == nullptr ) {
        m = mission::reserve_random( ORIGIN_ANY_NPC, av->pos_abs_omt(), av->getID() );
        if( m != nullptr ) {
            mp_mission_player_scope scope( *av );
            m->assign( *av );
            created = true;
        }
    }
    if( m == nullptr ) {
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "mission rebind fixture failed." ),
            static_cast<int>( m_bad ) );
        return true;
    }
    const int mission_id = m->get_id();
    const int avatar_id = av->getID().get_value();
    std::vector<mission *> &missions = session_missions_for( *av );
    if( std::find( missions.begin(), missions.end(), m ) == missions.end() ) {
        missions.push_back( m );
    }
    // A reconnect clears the per-session vector and rebuilds it from the
    // engine's assignment table.
    missions.clear();
    rebuild_session_missions( *av );
    bool rebuilt = false;
    for( mission *cand : session_missions_for( *av ) ) {
        if( cand != nullptr && cand->get_id() == mission_id ) {
            rebuilt = true;
            break;
        }
    }
    // Respawn/death cleanup is keyed by the avatar id. Clearing an unrelated
    // id must not evict this avatar's journal.
    const int probe_key = -1234567;
    mp_session_missions[probe_key] = { m };
    clear_session_missions_for( probe_key );
    const bool probe_cleared =
        mp_session_missions.find( probe_key ) == mp_session_missions.end();
    const bool own_kept = session_missions_for( *av ).size() == 1;
    const bool attributed = m->get_assigned_player_id() == av->getID();
    const bool ok = rebuilt && probe_cleared && own_kept && attributed;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "test mission rebind sid=%d avatar=%d mission=%d rebuilt=%d "
                      "probe=%d kept=%d attributed=%d created=%d ok=%d\n",
                      in.sid, avatar_id, mission_id, rebuilt ? 1 : 0,
                      probe_cleared ? 1 : 0, own_kept ? 1 : 0,
                      attributed ? 1 : 0, created ? 1 : 0, ok ? 1 : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "mission rebind ok=%d", ok ? 1 : 0 ),
        static_cast<int>( ok ? m_info : m_bad ) );
    if( created ) {
        auto &owned = session_missions_for( *av );
        owned.erase( std::remove( owned.begin(), owned.end(), m ), owned.end() );
        m->remove_active_world_mission( *m );
    }
    return true;
}

static std::map<int, double> mp_test_body_temp_before;

static bool mp_cmd_test_body_setup( const netplay::intent_request &in )
{
    // DDA MP v4.0a-357 test: session avatars are skipped by the vanilla NPC
    // body pass. Mark them scorching; the per-turn tick must cool them down.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    double sum = 0.0;
    int parts = 0;
    for( const bodypart_id &bp : av->get_all_body_parts() ) {
        if( bodypart *part = av->get_part( bp ) ) {
            part->set_temp_cur( BODYTEMP_SCORCHING );
            sum += units::to_celsius( part->get_temp_cur() );
            ++parts;
        }
    }
    mp_test_body_temp_before[in.sid] = sum;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test body setup sid=%d parts=%d sum=%.2f turn=%d\n",
                      in.sid, parts, sum, to_turn<int>( calendar::turn ) );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_test_body_verify( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const auto before_it = mp_test_body_temp_before.find( in.sid );
    const double before = before_it == mp_test_body_temp_before.end() ? 0.0 :
                          before_it->second;
    double after = 0.0;
    for( const bodypart_id &bp : av->get_all_body_parts() ) {
        if( const bodypart *part = av->get_part( bp ) ) {
            after += units::to_celsius( part->get_temp_cur() );
        }
    }
    const bool ok = before > 0.0 && after > 0.0 && after < before - 0.01;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test body verify sid=%d before=%.2f after=%.2f turn=%d ok=%d\n",
                      in.sid, before, after, to_turn<int>( calendar::turn ),
                      ok ? 1 : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "body tick ok=%d", ok ? 1 : 0 ),
        static_cast<int>( ok ? m_info : m_bad ) );
    av_send_status( in.sid );
    return true;
}

static bool mp_cmd_test_multi_field( const netplay::intent_request &in )
{
    // DDA MP v4.0a-366: put two fields on one tile and push a fresh frame.
    // The client must keep both (the old snapshot carried only the displayed
    // field). fd_blood/fd_smoke are permanent here, so no turn race.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    const tripoint_bub_ms p = av->pos_bub() + tripoint_rel_ms( 1, 0, 0 );
    if( here.inbounds( p ) ) {
        here.field_at( p ).clear();
        here.add_field( p, fd_blood, 1 );
        here.add_field( p, fd_smoke, 2 );
        const field &fld = here.field_at( p );
        int blood = 0;
        int smoke = 0;
        for( const auto &fp : fld ) {
            if( fp.second.get_field_type() == fd_blood.id() ) {
                blood = fp.second.get_field_intensity();
            } else if( fp.second.get_field_type() == fd_smoke.id() ) {
                smoke = fp.second.get_field_intensity();
            }
        }
        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
            std::fprintf( f,
                          "test multi field host sid=%d pos=%d,%d fields=%u blood=%d smoke=%d\n",
                          in.sid, p.x(), p.y(),
                          static_cast<unsigned>( fld.field_count() ), blood, smoke );
            std::fclose( f );
        }
        av_send_session_picture( in.sid, av->pos_bub(), av );
    }
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_test_frame_invalidate( const netplay::intent_request &in )
{
    // DDA MP v4.0a-367: put a ground item and a field on the avatar's tile,
    // then send a frame. The client shifts the interest frame away and must
    // drop the transient layers (SP map memory never stores items/fields).
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    const tripoint_bub_ms p = av->pos_bub();
    here.i_clear( p );
    here.field_at( p ).clear();
    here.add_item_or_charges( p, item( itype_id( "rock" ), calendar::turn ), false );
    here.add_field( p, fd_blood, 1 );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "test frame invalidate setup sid=%d pos=%d,%d items=%d fields=%u\n",
                      in.sid, p.x(), p.y(),
                      static_cast<int>( here.i_at( p ).size() ),
                      static_cast<unsigned>( here.field_at( p ).field_count() ) );
        std::fclose( f );
    }
    av_send_session_picture( in.sid, av->pos_bub(), av );
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_test_item_state( const netplay::intent_request &in )
{
    // DDA MP v4.0a-368: one ground item with non-default charges/rot/active.
    // The client mirror must reproduce them from the compact item descriptor.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    const tripoint_bub_ms p = av->pos_bub();
    here.i_clear( p );
    item it( itype_id( "mp_test_tool" ), calendar::turn );
    it.charges = 42;
    it.active = true;
    it.set_rot( 1_hours );
    here.add_item_or_charges( p, it, false );
    for( const item &ground : here.i_at( p ) ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
            std::fprintf( f,
                          "test item state host sid=%d pos=%d,%d type=%s charges=%d "
                          "rot=%d active=%d\n",
                          in.sid, p.x(), p.y(), ground.typeId().str().c_str(),
                          ground.charges, to_turns<int>( ground.get_rot() ),
                          ground.active ? 1 : 0 );
            std::fclose( f );
        }
        break;
    }
    av_send_session_picture( in.sid, av->pos_bub(), av );
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_test_item_contents( const netplay::intent_request &in )
{
    // DDA MP v4.0a-369: a magazine with real contents/ammo and an owner.
    // The compact descriptor carries uid/owner/ammo; the full tree comes on
    // demand through the ITEM_JSON frame.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    const tripoint_bub_ms p = av->pos_bub();
    here.i_clear( p );
    item mag( itype_id( "stanag10" ), calendar::turn );
    mag.ammo_set( itype_id( "556" ), 7 );
    mag.set_owner( faction_id( "your_followers" ) );
    here.add_item_or_charges( p, mag, false );
    for( const item &ground : here.i_at( p ) ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
            std::fprintf( f,
                          "test item contents host sid=%d pos=%d,%d uid=%lld owner=%s "
                          "ammo=%s remaining=%d contents=%zu\n",
                          in.sid, p.x(), p.y(),
                          static_cast<long long>( ground.uid().get_value() ),
                          ground.get_owner().str().c_str(),
                          ground.ammo_current().str().c_str(),
                          ground.ammo_remaining(),
                          static_cast<size_t>( ground.get_contents().size() ) );
            std::fclose( f );
        }
        break;
    }
    av_send_session_picture( in.sid, av->pos_bub(), av );
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_item_json( const netplay::intent_request &in )
{
    int64_t want = 0;
    try {
        want = std::stoll( in.data );
    } catch( ... ) {
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || want <= 0 ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    const tripoint_bub_ms center = av->pos_bub();
    constexpr int radius = 30;
    bool found = false;
    std::string json;
    for( int dy = -radius; dy <= radius && !found; ++dy ) {
        for( int dx = -radius; dx <= radius && !found; ++dx ) {
            const tripoint_bub_ms p = center + tripoint_rel_ms( dx, dy, 0 );
            if( !here.inbounds( p ) ) {
                continue;
            }
            for( const item &it : here.i_at( p ) ) {
                if( it.uid().get_value() != want ) {
                    continue;
                }
                std::ostringstream os;
                JsonOut js( os );
                it.serialize( js );
                json = os.str();
                found = true;
                break;
            }
        }
    }
    if( found ) {
        netplay::host_send_item_json_to_sid( in.sid, std::to_string( want ), json );
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "item json sid=%d uid=%lld found=%d bytes=%zu\n",
                      in.sid, static_cast<long long>( want ), found ? 1 : 0, json.size() );
        std::fclose( f );
    }
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_test_vehicle_extra( const netplay::intent_request &in )
{
    // DDA MP v4.0a-375: spawn a car in the avatar's view but not under it, so
    // the client must create an extra on-demand vehicle object.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    // Fixed offset: the test client requests this exact tile. A human run
    // uses the look panel instead.
    static const point offsets[] = { { 2, 0 } };
    vehicle *veh = nullptr;
    tripoint_bub_ms spawn = av->pos_bub();
    for( const point &off : offsets ) {
        const tripoint_bub_ms p = av->pos_bub() + tripoint_rel_ms( off.x, off.y, 0 );
        if( !here.inbounds( p ) || here.veh_at( p ) || !av->sees( here, p ) ) {
            continue;
        }
        veh = here.add_vehicle( vproto_id( "bicycle" ), p, 0_degrees, 0,
                                veh_spawn_status::PRISTINE, false, true );
        if( veh != nullptr && here.veh_at( av->pos_bub() ) ) {
            // The hull must not underlap the avatar, otherwise the normal
            // session-vehicle mirror already covers it.
            here.destroy_vehicle( veh );
            veh = nullptr;
            continue;
        }
        if( veh != nullptr ) {
            spawn = p;
            break;
        }
    }
    if( veh != nullptr ) {
        // Test fixture: make the spawned hull visible even if the room's
        // light cache says otherwise, so the client receives live vparts.
        auto &vc = here.access_cache( av->posz() ).visibility_cache;
        for( int i = 0; i < veh->part_count(); ++i ) {
            const tripoint_bub_ms pp = veh->bub_part_pos( here, veh->part( i ) );
            if( here.inbounds( pp ) ) {
                vc[pp.x()][pp.y()] = lit_level::LIT;
            }
        }
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test vehicle extra sid=%d pos=%d,%d ok=%d parts=%d\n",
                      in.sid, spawn.x(), spawn.y(), veh != nullptr ? 1 : 0,
                      veh != nullptr ? veh->part_count() : 0 );
        std::fclose( f );
    }
    av_send_session_picture( in.sid, av->pos_bub(), av );
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_test_vehicle_extra_destroy( const netplay::intent_request &in )
{
    // DDA MP v4.0a-377: remove the extra test bicycle from the host world.
    // Its vparts stop streaming, so the client must prune the on-demand
    // vehicle object after the TTL instead of keeping stale cargo/tools.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    const tripoint_bub_ms p = av->pos_bub() + tripoint_rel_ms( 2, 0, 0 );
    bool ok = false;
    int parts = 0;
    if( here.inbounds( p ) ) {
        if( const optional_vpart_position vp = here.veh_at( p ) ) {
            vehicle &veh = vp->vehicle();
            bool under_avatar = false;
            if( const optional_vpart_position avvp = here.veh_at( av->pos_bub() ) ) {
                under_avatar = &avvp->vehicle() == &veh;
            }
            if( !under_avatar ) {
                parts = veh.part_count();
                here.destroy_vehicle( &veh );
                ok = true;
            }
        }
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test vehicle extra destroy sid=%d pos=%d,%d ok=%d parts=%d\n",
                      in.sid, p.x(), p.y(), ok ? 1 : 0, parts );
        std::fclose( f );
    }
    av_send_session_picture( in.sid, av->pos_bub(), av );
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_test_creature_state( const netplay::intent_request &in )
{
    // DDA MP v4.0a-371: one zombie with non-default HP/effect and one NPC
    // with equipment/effect/attitude. The client mirror must reproduce both.
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    auto find_free = [&]( const tripoint_bub_ms & base ) {
        static const point offsets[] = {
            { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }, { 1, 1 },
            { -1, 1 }, { 1, -1 }, { -1, -1 }, { 2, 0 }, { -2, 0 }
        };
        for( const point &off : offsets ) {
            const tripoint_bub_ms p = base + tripoint_rel_ms( off.x, off.y, 0 );
            if( here.inbounds( p ) && here.passable( p ) &&
                get_creature_tracker().creature_at( p, true ) == nullptr ) {
                return p;
            }
        }
        return base;
    };
    const tripoint_bub_ms p1 = find_free( av->pos_bub() );
    monster *mon = g->place_critter_at( mtype_id( "mon_zombie" ), p1 );
    if( mon != nullptr ) {
        mon->set_hp( 37 );
        mon->add_effect( efftype_id( "stunned" ), 100_turns );
    }
    const tripoint_bub_ms p2 = find_free( av->pos_bub() );
    std::string unique_id;
    std::vector<trait_id> traits;
    npc *npc_ptr = nullptr;
    if( g->spawn_npc( p2, npc_template_id( "derelict_dweller" ), unique_id, traits,
                      std::nullopt ) ) {
        npc_ptr = get_creature_tracker().creature_at<npc>( p2 );
        if( npc_ptr != nullptr ) {
            npc_ptr->set_attitude( NPCATT_NULL );
            npc_ptr->set_part_hp_cur( bodypart_id( "arm_l" ), 7 );
            npc_ptr->add_effect( efftype_id( "stunned" ), 100_turns );
            npc_ptr->set_wielded_item( item( itype_id( "screwdriver" ), calendar::turn ) );
            // Deterministic outfit: the template may already wear a backpack,
            // so a repeated run would log bp=2 and fail the fixed expectation.
            npc_ptr->clear_worn();
            npc_ptr->wear_item( item( itype_id( "backpack" ), calendar::turn ), false );
            npc_ptr->i_add( item( itype_id( "rock" ), calendar::turn ) );
        }
    }
    const std::string npc_wield =
        npc_ptr != nullptr && npc_ptr->get_wielded_item() ?
        npc_ptr->get_wielded_item()->typeId().str() : std::string();
    const int npc_backpacks =
        npc_ptr != nullptr ? npc_ptr->worn.amount_worn( itype_id( "backpack" ) ) : 0;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "test creature host sid=%d mon=%d pos=%d,%d hp=%d stunned=%d "
                      "attitude=%d seed=%u npc=%d id=%d pos2=%d,%d arm_l=%d stunned=%d "
                      "wield=%s bp=%d attitude=%d\n",
                      in.sid, mon != nullptr ? 1 : 0, p1.x(), p1.y(),
                      mon != nullptr ? mon->get_hp() : -1,
                      mon != nullptr && mon->has_effect( efftype_id( "stunned" ) ) ? 1 : 0,
                      mon != nullptr ? static_cast<int>( mon->attitude_to( *av ) ) : -1,
                      mon != nullptr ? mp_monster_sprite_seed( *mon ) : 0u,
                      npc_ptr != nullptr ? 1 : 0,
                      npc_ptr != nullptr ?
                      static_cast<int>( npc_ptr->getID().get_value() ) : -1,
                      p2.x(), p2.y(),
                      npc_ptr != nullptr ?
                      npc_ptr->get_part_hp_cur( bodypart_id( "arm_l" ) ) : -1,
                      npc_ptr != nullptr && npc_ptr->has_effect( efftype_id( "stunned" ) ) ? 1 : 0,
                      npc_wield.c_str(), npc_backpacks,
                      npc_ptr != nullptr ? static_cast<int>( npc_ptr->get_attitude() ) : -1 );
        std::fclose( f );
    }
    av_send_session_picture( in.sid, av->pos_bub(), av );
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static uint64_t mp_vehicle_object_hash( const vehicle &veh )
{
    uint64_t h = 1469598103934665603ULL;
    mp_hash_u64( h, static_cast<uint64_t>( veh.part_count() ) );
    for( int i = 0; i < veh.part_count(); ++i ) {
        const vehicle_part &p = veh.part( i );
        mp_hash_str( h, p.info().id.str() );
        mp_hash_u64( h, static_cast<uint64_t>( p.mount.x() ) );
        mp_hash_u64( h, static_cast<uint64_t>( p.mount.y() ) );
        mp_hash_u64( h, static_cast<uint64_t>( p.damage() ) );
        mp_hash_u64( h, static_cast<uint64_t>( p.ammo_remaining() ) );
        const std::vector<item> &tools = veh.get_tools( p );
        mp_hash_u64( h, static_cast<uint64_t>( tools.size() ) );
        for( const item &tool : tools ) {
            mp_hash_str( h, tool.typeId().str() );
        }
    }
    return h;
}

static bool mp_cmd_vehicle_json( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    tripoint_bub_ms p = av->pos_bub();
    if( in.args.size() >= 3 ) {
        p += tripoint_rel_ms( in.args[0], in.args[1], in.args[2] );
    }
    g->mp_anchor_map_on( *av, true );
    map &here = get_map();
    bool found = false;
    std::string json;
    tripoint_abs_ms veh_abs = tripoint_abs_ms::zero;
    uint64_t veh_hash = 0;
    if( here.inbounds( p ) ) {
        if( const optional_vpart_position vp = here.veh_at( p ) ) {
            vehicle &veh = vp->vehicle();
            std::ostringstream os;
            JsonOut js( os );
            veh.serialize( js );
            json = os.str();
            veh_abs = veh.pos_abs();
            found = true;
            veh_hash = mp_vehicle_object_hash( veh );
            netplay::host_send_vehicle_json_to_sid( in.sid, veh_abs, av->pos_abs(),
                                                    veh_hash, json );
        }
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "vehicle json sid=%d pos=%d,%d found=%d veh=%d,%d bytes=%zu "
                      "hash=%llx\n",
                      in.sid, p.x(), p.y(), found ? 1 : 0, veh_abs.x(), veh_abs.y(),
                      json.size(), static_cast<unsigned long long>( veh_hash ) );
        std::fclose( f );
    }
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_mission_ui( const netplay::intent_request &in )
{
    return netplay::host_send_native_missions( in.sid );
}

static bool mp_cmd_test_mission_ui_spawn( const netplay::intent_request &in )
{
    // DDA MP v4.0a-342 test: give the session one active mission and stream it
    // for the native mission_ui.
    static std::vector<std::unique_ptr<mission>> test_missions;
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    try {
        auto m = std::make_unique<mission>();
        JsonValue jv = json_loader::from_string(
                            R"({"type_id":"MISSION_GET_INHALER","status":"in_progress","target":[0,0,0]})" );
        m->deserialize( jv.get_object() );
        session_missions_for( *av ).push_back( m.get() );
        test_missions.push_back( std::move( m ) );
    } catch( ... ) {
        mp_ctrl_log( "test mission ui spawn failed" );
    }
    return netplay::host_send_native_missions( in.sid );
}

static bool mp_cmd_pick_style( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr && !in.data.empty() ) {
        const matype_id style( in.data );
        if( style.is_valid() && av->martial_arts_data->has_martialart( style ) ) {
            av->martial_arts_data->set_style( style );
            av_send_status( in.sid );
        }
    }
    return true;
}

static bool mp_cmd_default_ammo( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr && !in.data.empty() ) {
        for( item *it : av->inv_dump() ) {
            if( it != nullptr && it->get_var( "mp_uid", std::string() ) == in.data ) {
                av->ammo_location = item_location( *av, it );
                av_send_status( in.sid );
                break;
            }
        }
    }
    return true;
}

static bool mp_cmd_recraft( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    if( av->lastrecipe.is_null() ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "Craft something first." ),
            static_cast<int>( m_info ) );
        return true;
    }
    const int batch = std::max( 1, av->last_batch );
    g->mp_anchor_map_on( *av, true );
    const std::size_t msg_before = Messages::generation();
    av->make_craft( av->lastrecipe, batch );
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    mp_forward_new_messages( in.sid, msg_before );
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_craft( const netplay::intent_request &in )
{
    if( in.data.empty() ) {
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const recipe_id rid( in.data );
    if( !rid.is_valid() ) {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "Unknown recipe." ), static_cast<int>( m_info ) );
        return true;
    }
    const int batch = in.args.empty() ? 1 : std::max( 1, in.args[0] );
    g->mp_anchor_map_on( *av, true );
    const std::size_t msg_before = Messages::generation();
    if( in.action == "craft.all" ) {
        av->make_all_craft( rid, batch, std::nullopt );
    } else {
        av->make_craft( rid, batch );
    }
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    mp_forward_new_messages( in.sid, msg_before );
    g->mp_anchor_map_on( get_avatar() );
    return true;
}

static bool mp_cmd_test_int_prompt( const netplay::intent_request &in )
{
    // DDA MP v4.0a-311 test: exercise the bridged query_int round trip.
    int value = 42;
    const bool ok = query_int( value, true, netplay::fork_text( "Test integer:" ) );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test int prompt sid=%d ok=%d value=%d\n",
                      in.sid, ok ? 1 : 0, value );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "int prompt ok=%d value=%d", ok ? 1 : 0, value ),
        static_cast<int>( m_info ) );
    return true;
}

static bool mp_cmd_test_prompt_timeout( const netplay::intent_request &in )
{
    // DDA MP v4.0a-357 test: an unanswered prompt must return cancel to the
    // caller and must not fall through to a host-side menu.
    int value = 42;
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = query_int( value, true, netplay::fork_text( "Test timeout:" ) );
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0 ).count();
    const bool pass = !ok && value == 42 && ms >= 1000;
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f, "test prompt timeout sid=%d ok=%d value=%d ms=%lld pass=%d\n",
                      in.sid, ok ? 1 : 0, value, ms, pass ? 1 : 0 );
        std::fclose( f );
    }
    netplay::host_send_event_to_sid(
        in.sid, string_format( "prompt timeout ok=%d", pass ? 1 : 0 ),
        static_cast<int>( pass ? m_info : m_bad ) );
    return true;
}

static bool mp_cmd_test_spell_cast( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av != nullptr ) {
        const spell_id id( "bio_nl_antigravity_jump_spell" );
        if( id.is_valid() ) {
            av->magic->learn_spell( id, *av, true );
            spell &sp = av->magic->get_spell( id );
            const tripoint_bub_ms target =
                av->pos_bub() + tripoint_rel_ms( 1, 0, 0 );
            const bool ok = av->cast_spell(
                                sp, false,
                                std::optional<tripoint_bub_ms>( target ) );
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "test spell cast sid=%d id=%s ok=%d\n",
                              in.sid, id.str().c_str(), ok ? 1 : 0 );
                std::fclose( f );
            }
            av_mark_acted( in.sid );
            av_send_status( in.sid );
        }
    }
    return true;
}

static bool mp_cmd_cast_spell( const netplay::intent_request &in )
{
    if( in.args.size() < 2 || in.data.empty() ) {
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const spell_id id( in.data );
    if( !id.is_valid() || !av->magic->knows_spell( id ) ) {
        netplay::host_send_event_fmt_to_sid(
            in.sid, "You don't know that spell.", {},
            static_cast<int>( m_info ) );
        return true;
    }
    spell &sp = av->magic->get_spell( id );
    const tripoint_bub_ms target =
        av->pos_bub() + tripoint_rel_ms( in.args[0], in.args[1], 0 );
    const std::vector<tripoint_bub_ms> valid =
        sp.targetable_locations( *av );
    if( target != av->pos_bub() &&
        std::find( valid.begin(), valid.end(), target ) == valid.end() ) {
        netplay::host_send_event_fmt_to_sid(
            in.sid, "Invalid target.", {},
            static_cast<int>( m_info ) );
    } else if( av->cast_spell( sp, false,
                               std::optional<tripoint_bub_ms>( target ) ) ) {
        av_mark_acted( in.sid );
        av_send_status( in.sid );
        av_send_session_picture( in.sid, av->pos_bub(), av );
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "spell cast sid=%d id=%s dx=%d dy=%d\n",
                          in.sid, id.str().c_str(), in.args[0], in.args[1] );
            std::fclose( f );
        }
    }
    return true;
}

static bool mp_cmd_mission_journal( const netplay::intent_request &in )
{
    mp_send_mission_journal( in.sid );
    return true;
}

static bool mp_cmd_autoattack( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || av->is_dead() ) {
        return true;
    }
    map &here = get_map();
    g->mp_anchor_map_on( *av, true );
    static const json_character_flag cannot_attack( "CANNOT_ATTACK" );
    if( av->has_flag( cannot_attack ) ) {
        netplay::host_send_event_fmt_to_sid(
            in.sid, "You are incapable of attacking!", {},
            static_cast<int>( m_info ) );
        if( !netplay::host_avatar_keys_pending() ) {
            g->mp_anchor_map_on( get_avatar() );
        }
        return true;
    }
    const item_location weapon = av->get_wielded_item();
    const int reach = weapon ? weapon->reach_range( *av ).first : 1;
    std::vector<Creature *> critters =
        av->get_targetable_creatures( reach, true );
    critters.erase( std::remove_if( critters.begin(), critters.end(),
    [av, reach]( const Creature * c ) {
        if( reach == 1 && !av->is_adjacent( c, true ) ) {
            return true;
        }
        if( !av->can_reach_attack( *c ) ) {
            return true;
        }
        if( !c->is_npc() ) {
            return false;
        }
        return !dynamic_cast<const npc &>( *c ).is_enemy();
    } ), critters.end() );
    const int target_count = static_cast<int>( critters.size() );
    if( critters.empty() ) {
        netplay::host_send_event_fmt_to_sid(
            in.sid, "No hostile creature in reach.  Waiting a turn.", {},
            static_cast<int>( m_info ) );
        // DDA MP v4.0a-345: safe mode is host/avatar state. A remote client
        // simply pauses; running the host check here would read g->u and the
        // host's monster cache.
        av->pause();
        av_move_pool[in.sid] = 0;
        av->set_moves( 0 );
        av_mark_acted( in.sid );
    } else {
        const auto rate = []( const Creature & c ) -> float {
            if( const npc *np = dynamic_cast<const npc *>( &c ) ) {
                if( item_location w = np->get_wielded_item() ) {
                    return np->evaluate_weapon( *w );
                }
                return np->unarmed_value();
            }
            if( const monster *mon = dynamic_cast<const monster *>( &c ) ) {
                return mon->type->get_total_difficulty();
            }
            return 0.0f;
        };
        Creature &best = **std::max_element(
                              critters.begin(), critters.end(),
        [&rate]( const Creature * l, const Creature * r ) {
            return rate( *l ) > rate( *r );
        } );
        const tripoint_rel_ms diff = best.pos_bub() - av->pos_bub();
        const bool adjacent = std::abs( diff.x() ) <= 1 &&
                              std::abs( diff.y() ) <= 1 && diff.z() == 0;
        const int hp_before = best.is_dead_state() ? 0 : best.get_hp();
        const std::size_t atk_msg_before = Messages::generation();
        bool did_attack = false;
        if( adjacent ) {
            av->melee_attack( best, true );
            did_attack = true;
            monster *mon = dynamic_cast<monster *>( &best );
            if( mon != nullptr && mon->is_hallucination() &&
                !mon->is_dead_state() ) {
                mon->die( &here, av );
            }
        } else if( weapon && !av->used_weapon() &&
                   !weapon->is_gun() ) {
            netplay::host_send_event_fmt_to_sid(
                in.sid,
                "You can't use reach attacks while forcing "
                "yourself to fight unarmed.", {},
                static_cast<int>( m_info ) );
        } else {
            av->reach_attack( best.pos_bub() );
            did_attack = true;
        }
        if( did_attack ) {
            const std::size_t atk_new = Messages::generation() - atk_msg_before;
            if( atk_new > 0 ) {
                Messages::remove_last( std::min( atk_new, Messages::size() ) );
            }
            const bool dead = best.is_dead_state();
            const int hp_after = dead ? 0 : best.get_hp();
            if( dead ) {
                netplay::host_send_event_fmt_to_sid(
                    in.sid, "The %s dies!", { mp_creature_arg( &best ) },
                    static_cast<int>( m_good ) );
            } else if( hp_after < hp_before ) {
                netplay::host_send_event_fmt_to_sid(
                    in.sid, "You hit %1$s for %2$d damage.",
                    { mp_creature_arg( &best ),
                      std::to_string( hp_before - hp_after ) },
                    static_cast<int>( m_good ) );
            } else {
                netplay::host_send_event_to_sid(
                    in.sid, netplay::fork_text( "You miss." ),
                    static_cast<int>( m_info ) );
            }
        }
    }
    if( !av->is_dead() ) {
        av_mark_acted( in.sid );
    }
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "autoattack sid=%d targets=%d\n", in.sid,
                      target_count );
        std::fclose( f );
    }
    if( !netplay::host_avatar_keys_pending() ) {
        g->mp_anchor_map_on( get_avatar() );
    }
    return true;
}

static bool mp_cmd_fire( const netplay::intent_request &in )
{
    if( in.args.size() < 3 ) {
        return true;
    }
    shared_ptr_fast<npc> npc_ptr;
    const auto sid_it = av_sid_to_npc.find( in.sid );
    if( sid_it != av_sid_to_npc.end() ) {
        npc_ptr = av_find_npc( sid_it->second );
    }
    if( !npc_ptr || !av_npc_alive( npc_ptr ) ) {
        return true;
    }
    npc *av = npc_ptr.get();
    g->mp_anchor_map_on( *av, true );
    const tripoint_bub_ms from = av->pos_bub();
    const tripoint_bub_ms tgt = from + tripoint_rel_ms( in.args[0], in.args[1], 0 );
    const int shots = std::max( 1, in.args[2] );
    const item_location gun = av->get_wielded_item();
    if( gun && gun->is_gun() ) {
        map &here = get_map();
        const int dist = std::max( std::abs( in.args[0] ), std::abs( in.args[1] ) );
        const int range = gun->gun_range( av );
        if( dist < 1 ) {
            netplay::host_send_event_to_sid(
                in.sid, netplay::fork_text( "You can't shoot yourself." ),
                static_cast<int>( m_info ) );
        } else if( range <= 0 || dist > range ) {
            netplay::host_send_event_to_sid(
                in.sid, netplay::fork_text( "Target out of range." ),
                static_cast<int>( m_info ) );
        } else if( !av->sees( here, tgt ) ) {
            netplay::host_send_event_to_sid(
                in.sid, netplay::fork_text( "You don't have a clear shot." ),
                static_cast<int>( m_info ) );
        } else {
            const std::size_t msg_before = Messages::generation();
            av->fire_gun( tgt, shots );
            av_move_pool[in.sid] = std::max( 0, av->get_moves() );
            av->set_moves( av_move_pool[in.sid] );
            av_mark_acted( in.sid );
            if( av_move_pool[in.sid] <= 0 && !netplay::host_session_afk( in.sid ) &&
                !netplay::long_wait_active() ) {
                av_waiting_for_turn[in.sid] = true;
                netplay::host_send_hover_to_sid(
                    in.sid, netplay::fork_text( "Waiting for other players..." ) );
            } else {
                netplay::host_send_hover_to_sid( in.sid, "" );
            }
            av_send_session_picture( in.sid, av->pos_bub(), av );
            mp_forward_new_messages( in.sid, msg_before );
        }
    } else {
        netplay::host_send_event_to_sid(
            in.sid, netplay::fork_text( "You are not wielding a gun." ),
            static_cast<int>( m_info ) );
    }
    g->mp_anchor_map_on( get_avatar() );
    return true;
}

static bool mp_cmd_chat( const netplay::intent_request &in )
{
    if( in.data.empty() ) {
        return true;
    }
    std::string nick = host_session_name( in.sid );
    if( nick.empty() ) {
        nick = "player";
    }
    const std::string line = string_format( "%s: %s", nick, in.data );
    host_broadcast_event( line, static_cast<int>( m_info ) );
    add_msg( "%s", line );
    return true;
}

/* DDA MP v4.0a-307: NPC menus are adjacent-only, like the stock talk/trade
 * paths. Reject arbitrary offsets sent by a client. */
static bool mp_npc_target_ok( const netplay::intent_request &in )
{
    if( in.args.size() < 2 ) {
        return false;
    }
    const int dx = in.args[0];
    const int dy = in.args[1];
    return std::abs( dx ) <= 1 && std::abs( dy ) <= 1 && !( dx == 0 && dy == 0 );
}

static bool mp_cmd_talk_npc( const netplay::intent_request &in )
{
    if( in.args.size() < 2 ) {
        return true;
    }
    if( !mp_npc_target_ok( in ) ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "That NPC is too far away." ), static_cast<int>( m_info ) );
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const tripoint_bub_ms p = av->pos_bub() +
                              tripoint_rel_ms( in.args[0], in.args[1], 0 );
    Creature *cr = get_creature_tracker().creature_at( p );
    npc *other = dynamic_cast<npc *>( cr );
    if( other != nullptr && other != av && !other->is_enemy() &&
        !mp_is_player_creature( other ) ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "npc talk sid=%d npc=%s dx=%d dy=%d\n",
                          in.sid, other->get_name().c_str(), in.args[0], in.args[1] );
            std::fclose( f );
        }
        mp_start_dialogue( in.sid, *av, *other );
    }
    return true;
}

static bool mp_cmd_dialogue_choice( const netplay::intent_request &in )
{
    const auto dit = mp_dialogues.find( in.sid );
    if( dit == mp_dialogues.end() ) {
        return true;
    }
    const int idx = in.args.empty() ? -1 : in.args[0];
    if( idx < 0 || idx >= static_cast<int>( dit->second->responses.size() ) ) {
        mp_end_dialogue( in.sid, "" );
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        mp_end_dialogue( in.sid, "" );
        return true;
    }
    dialogue &d = *dit->second;
    // DDA MP v4.0a-345: effects must resolve "the player" to the client's
    // session avatar, not to the host avatar.
    mp_player_character_scope player_scope( *av );
    mp_mission_player_scope mission_scope( *av );
    talk_response chosen = d.responses[idx];
    if( chosen.mission_selected != nullptr ) {
        d.actor( true )->select_mission( chosen.mission_selected );
    }
    d.actor( true )->store_chosen_training( chosen.skill, chosen.style,
                                            chosen.dialogue_spell, chosen.proficiency );
    const bool success = chosen.trial.roll( d );
    talk_effect_t const &effects = success ? chosen.success : chosen.failure;
    const talk_topic next = effects.apply( d );
    talk_effect_t::update_missions( d );
    if( d.done || next.id == "TALK_DONE" ) {
        mp_end_dialogue( in.sid, fork_text( "Conversation ended." ) );
        return true;
    }
    if( next.id == "TALK_NONE" ) {
        if( !d.topic_stack.empty() ) {
            d.topic_stack.pop_back();
        }
    } else {
        d.add_topic( next );
    }
    if( d.topic_stack.empty() ) {
        mp_end_dialogue( in.sid, fork_text( "Conversation ended." ) );
    } else {
        mp_send_dialogue_state( in.sid );
    }
    return true;
}

static bool mp_cmd_mission_offers( const netplay::intent_request &in )
{
    if( in.args.size() < 2 ) {
        return true;
    }
    if( !mp_npc_target_ok( in ) ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "That NPC is too far away." ), static_cast<int>( m_info ) );
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const tripoint_bub_ms p = av->pos_bub() +
                              tripoint_rel_ms( in.args[0], in.args[1], 0 );
    Creature *cr = get_creature_tracker().creature_at( p );
    npc *other = dynamic_cast<npc *>( cr );
    if( other != nullptr && other != av && !other->is_enemy() &&
        !mp_is_player_creature( other ) ) {
        if( const char *test_mission = std::getenv( "DDA_MP_TEST_NPC_MISSION" );
            test_mission != nullptr && test_mission[0] != '\0' &&
            other->chatbin.missions.empty() ) {
            mission *m = mission::reserve_random( ORIGIN_ANY_NPC,
                                                  other->pos_abs_omt(),
                                                  other->getID() );
            if( m != nullptr ) {
                other->chatbin.missions.push_back( m );
            }
        }
        other->chatbin.check_missions();
        mp_send_mission_offers( in.sid, *other );
    } else if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "missions request sid=%d dx=%d dy=%d result=no_npc\n",
                      in.sid, in.args[0], in.args[1] );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_mission_accept( const netplay::intent_request &in )
{
    if( in.args.size() < 3 ) {
        return true;
    }
    if( !mp_npc_target_ok( in ) ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "That NPC is too far away." ), static_cast<int>( m_info ) );
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const tripoint_bub_ms p = av->pos_bub() +
                              tripoint_rel_ms( in.args[0], in.args[1], 0 );
    Creature *cr = get_creature_tracker().creature_at( p );
    npc *other = dynamic_cast<npc *>( cr );
    const int idx = in.args[2];
    if( other != nullptr && other != av && idx >= 0 &&
        idx < static_cast<int>( other->chatbin.missions.size() ) ) {
        mission *m = other->chatbin.missions[idx];
        if( m != nullptr && !m->is_assigned() ) {
            {
                mp_mission_player_scope mp_as_player( *av );
                m->assign( *av );
            }
            other->chatbin.missions.erase( other->chatbin.missions.begin() + idx );
            other->chatbin.missions_assigned.push_back( m );
            session_missions_for( *av ).push_back( m );
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "mission accept sid=%d npc=%s mission=%s result=ok\n",
                              in.sid, other->get_name().c_str(), m->name().c_str() );
                std::fclose( f );
            }
            netplay::host_send_event_fmt_to_sid(
                in.sid, "Mission accepted: %s",
                { "\x02N" + m->mission_id().str() },
                static_cast<int>( m_good ) );
        }
    } else if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "mission accept sid=%d dx=%d dy=%d idx=%d result=no_npc\n",
                      in.sid, in.args[0], in.args[1], idx );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_mission_turnin_list( const netplay::intent_request &in )
{
    if( in.args.size() < 2 ) {
        return true;
    }
    if( !mp_npc_target_ok( in ) ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "That NPC is too far away." ), static_cast<int>( m_info ) );
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const tripoint_bub_ms p = av->pos_bub() +
                              tripoint_rel_ms( in.args[0], in.args[1], 0 );
    Creature *cr = get_creature_tracker().creature_at( p );
    npc *other = dynamic_cast<npc *>( cr );
    if( other != nullptr && other != av && !other->is_enemy() ) {
        mp_send_mission_turnins( in.sid, *av, *other );
    }
    return true;
}

static bool mp_cmd_mission_turnin( const netplay::intent_request &in )
{
    if( in.args.size() < 3 ) {
        return true;
    }
    if( !mp_npc_target_ok( in ) ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "That NPC is too far away." ), static_cast<int>( m_info ) );
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const tripoint_bub_ms p = av->pos_bub() +
                              tripoint_rel_ms( in.args[0], in.args[1], 0 );
    Creature *cr = get_creature_tracker().creature_at( p );
    npc *other = dynamic_cast<npc *>( cr );
    const int uid = in.args[2];
    if( netplay::mp_diag_enabled() ) {
        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "turnin req sid=%d av=%d other=%d uid=%d\n",
                          in.sid, av != nullptr ? 1 : 0,
                          other != nullptr ? 1 : 0, uid );
            std::fclose( f );
        }
    }
    if( other == nullptr || other == av ) {
        return true;
    }
    for( mission *m : session_missions_for( *av ) ) {
        const bool found = m != nullptr && m->get_id() == uid &&
                           m->get_assigned_player_id() == av->getID();
        if( netplay::mp_diag_enabled() ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "turnin cand sid=%d id=%d found=%d assigned=%d\n",
                              in.sid, m != nullptr ? m->get_id() : -1,
                              found ? 1 : 0,
                              m != nullptr && m->is_assigned() ? 1 : 0 );
                std::fclose( f );
            }
        }
        if( !found ) {
            continue;
        }
        const auto assigned = std::find( other->chatbin.missions_assigned.begin(),
                                         other->chatbin.missions_assigned.end(), m );
        if( assigned == other->chatbin.missions_assigned.end() ||
            !mp_mission_ready_to_turn_in( m, *av, *other ) ) {
            if( netplay::mp_diag_enabled() ) {
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "turnin reject sid=%d uid=%d assigned=%d ready=%d\n",
                                  in.sid, uid,
                                  assigned != other->chatbin.missions_assigned.end() ? 1 : 0,
                                  mp_mission_ready_to_turn_in( m, *av, *other ) ? 1 : 0 );
                    std::fclose( f );
                }
            }
            break;
        }
        if( netplay::mp_diag_enabled() ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "turnin wrap sid=%d uid=%d\n", in.sid, uid );
                std::fclose( f );
            }
        }
        {
            mp_quiet_remote_data quiet;
            mp_mission_player_scope mp_as_player( *av );
            m->wrap_up( *av );
        }
        other->chatbin.missions_assigned.erase( assigned );
        other->op_of_u.owed += m->get_value();
        netplay::host_send_event_fmt_to_sid(
            in.sid, "Mission completed: %s",
            { "\x02N" + m->mission_id().str() },
            static_cast<int>( m_good ) );
        if( m->has_generic_rewards() && m->get_value() > 0 ) {
            mp_trade_credit[in.sid] += m->get_value();
            netplay::host_send_event_to_sid(
                in.sid,
                string_format( fork_text( "Reward credit: %s" ),
                               format_money( m->get_value() ) ),
                static_cast<int>( m_good ) );
        }
        mp_send_mission_journal( in.sid );
        break;
    }
    return true;
}

static bool mp_cmd_travel_start( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr || in.args.size() < 3 ) {
        return true;
    }
    const bool driving = in.args.size() >= 4 && in.args[3] != 0;
    const tripoint_abs_omt dest( in.args[0], in.args[1], in.args[2] );
    if( dest == av->pos_abs_omt() ) {
        return true;
    }
    overmap_path_params params;
    map &here = get_map();
    vehicle *player_veh = nullptr;
    if( driving ) {
        const optional_vpart_position vp = here.veh_at( av->pos_bub() );
        player_veh = veh_pointer_or_null( vp );
        if( player_veh == nullptr || !av->in_vehicle || !av->controlling_vehicle ) {
            netplay::host_send_event_to_sid(
                in.sid, fork_text( "You are not driving a vehicle." ),
                static_cast<int>( m_info ) );
            return true;
        }
        const bool can_fly =
            player_veh->is_rotorcraft( here ) && player_veh->is_flying_in_air();
        const bool can_float = player_veh->can_float( here );
        const bool can_drive = player_veh->valid_wheel_config( here );
        if( can_fly ) {
            params = overmap_path_params::for_aircraft();
        } else if( can_float && !can_drive ) {
            params = overmap_path_params::for_watercraft();
        } else if( can_drive ) {
            const float offroad_coeff = player_veh->k_traction(
                                            here, player_veh->wheel_area() *
                                            player_veh->average_offroad_rating() );
            const bool tiny = player_veh->get_points().size() <= 3;
            params = overmap_path_params::for_land_vehicle(
                         offroad_coeff, tiny, can_float );
        } else {
            netplay::host_send_event_to_sid(
                in.sid, fork_text( "This vehicle cannot travel there." ),
                static_cast<int>( m_info ) );
            return true;
        }
    } else {
        params = overmap_path_params::for_player();
        static const json_character_flag levitation_flag( "LEVITATION" );
        if( av->has_flag( levitation_flag ) ) {
            params.set_cost( oter_travel_cost_type::air, 8 );
        }
    }
    const std::vector<tripoint_abs_omt> path =
        overmap_buffer.get_travel_path( av->pos_abs_omt(), dest, params ).points;
    if( path.empty() ) {
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "Unable to find a path there." ),
            static_cast<int>( m_info ) );
        return true;
    }
    av->omt_path = path;
    if( driving ) {
        av->assign_activity( autodrive_activity_actor() );
    } else {
        av->assign_activity( activity_id( "ACT_TRAVELLING" ) );
    }
    av_mark_acted( in.sid );
    av_send_status( in.sid );
    av_send_session_picture( in.sid, av->pos_bub(), av );
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "travel start sid=%d dest=%d,%d,%d path=%d\n",
                      in.sid, dest.x(), dest.y(), dest.z(),
                      static_cast<int>( path.size() ) );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_test_travel_drive_setup( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    map &here = get_map();
    if( !here.veh_at( av->pos_bub() ) ) {
        if( std::getenv( "DDA_MP_TEST_SPAWN_CAR" ) != nullptr ) {
            mp_test_spawn_car( *av );
        }
    }
    const optional_vpart_position vp = here.veh_at( av->pos_bub() );
    if( !vp ) {
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "You are not in a vehicle." ), static_cast<int>( m_info ) );
        return true;
    }
    vehicle &veh = vp->vehicle();
    tripoint_bub_ms controls = veh.pos_bub( here );
    for( int i = 0; i < veh.part_count(); ++i ) {
        if( veh.part( i ).info().has_flag( "CONTROLS" ) ) {
            controls = veh.bub_part_pos( here, veh.part( i ) );
            break;
        }
    }
    for( int i = 0; i < veh.part_count(); ++i ) {
        vehicle_part &pt = veh.part( i );
        if( pt.is_battery() ) {
            pt.ammo_set( itype_id( "battery" ), 5000 );
        } else if( pt.is_tank() && pt.get_base().empty() ) {
            pt.ammo_set( itype_id( "gasoline" ), 200 );
        }
    }
    if( av->in_vehicle && av->pos_bub() != controls ) {
        here.unboard_vehicle( av->pos_bub(), false );
    }
    av->setpos( here, controls, false );
    here.board_vehicle( controls, av );
    av->controlling_vehicle = true;
    veh.engine_on = true;

    const tripoint_abs_omt start = av->pos_abs_omt();
    // The test world starts mostly unexplored; reveal the local block so the
    // same known-map rules the player UI uses can find a route.
    overmap_buffer.reveal( start, 40 );
    const bool can_float = veh.can_float( here );
    const bool can_drive = veh.valid_wheel_config( here );
    overmap_path_params params;
    if( can_drive ) {
        const float offroad_coeff = veh.k_traction(
                                        here, veh.wheel_area() * veh.average_offroad_rating() );
        params = overmap_path_params::for_land_vehicle(
                     offroad_coeff, veh.get_points().size() <= 3, can_float );
    } else if( can_float ) {
        params = overmap_path_params::for_watercraft();
    } else {
        params = overmap_path_params::for_aircraft();
    }
    tripoint_abs_omt dest = start;
    int path_len = 0;
    for( int radius = 1; radius <= 40 && path_len == 0; ++radius ) {
        static const point omt_offs[] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 },
            { 1, 1 }, { -1, 1 }, { 1, -1 }, { -1, -1 }
        };
        for( const point &off : omt_offs ) {
            const tripoint_abs_omt candidate( start.x() + off.x * radius,
                                              start.y() + off.y * radius,
                                              start.z() );
            const std::vector<tripoint_abs_omt> path =
                overmap_buffer.get_travel_path( start, candidate, params ).points;
            if( !path.empty() ) {
                dest = candidate;
                path_len = static_cast<int>( path.size() );
                break;
            }
        }
    }
    int started = 0;
    if( path_len > 0 ) {
        netplay::intent_request req;
        req.sid = in.sid;
        req.action = "travel_start";
        req.args = { dest.x(), dest.y(), dest.z(), 1 };
        started = mp_cmd_travel_start( req ) ? 1 : 0;
    }
    const std::string act = av->activity ? av->activity.id().str() : "-";
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "test travel drive setup sid=%d driving=%d in_veh=%d ctrl=%d "
                      "drive=%d float=%d dest=%d,%d path=%d activity=%s started=%d\n",
                      in.sid, veh.engine_on ? 1 : 0, av->in_vehicle ? 1 : 0,
                      av->controlling_vehicle ? 1 : 0, can_drive ? 1 : 0,
                      can_float ? 1 : 0, dest.x(), dest.y(),
                      path_len, act.c_str(), started );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_test_travel_drive_verify( const netplay::intent_request &in )
{
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const std::string act = av->activity ? av->activity.id().str() : "-";
    const bool autodrive = act == "ACT_AUTODRIVE";
    int canceled = 0;
    if( autodrive ) {
        av->cancel_activity();
        canceled = 1;
    }
    const std::string after = av->activity ? av->activity.id().str() : "-";
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        std::fprintf( f,
                      "test travel drive verify sid=%d activity=%s autodrive=%d "
                      "canceled=%d after=%s omt=%d,%d,%d\n",
                      in.sid, act.c_str(), autodrive ? 1 : 0, canceled,
                      after.c_str(), av->pos_abs_omt().x(), av->pos_abs_omt().y(),
                      av->pos_abs_omt().z() );
        std::fclose( f );
    }
    return true;
}

static bool mp_cmd_trade_list( const netplay::intent_request &in )
{
    if( in.args.size() < 2 ) {
        return true;
    }
    if( !mp_npc_target_ok( in ) ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "That NPC is too far away." ), static_cast<int>( m_info ) );
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const tripoint_bub_ms p = av->pos_bub() +
                              tripoint_rel_ms( in.args[0], in.args[1], 0 );
    Creature *cr = get_creature_tracker().creature_at( p );
    npc *other = dynamic_cast<npc *>( cr );
    const int mode = in.args.size() >= 3 ? in.args[2] : 0;
    if( other != nullptr && other != av && !other->is_enemy() ) {
        if( const char *test_cash = std::getenv( "DDA_MP_TEST_NPC_CASH" );
            test_cash != nullptr && test_cash[0] != '\0' ) {
            other->cash = std::max( other->cash, std::atoi( test_cash ) );
        }
        mp_send_trade_list( in.sid, *av, *other, mode == 1 ? 1 : 0 );
    }
    return true;
}

static bool mp_cmd_trade( const netplay::intent_request &in )
{
    if( in.args.size() < 3 ) {
        return true;
    }
    if( !mp_npc_target_ok( in ) ) {
        netplay::host_send_event_to_sid(
            in.sid, _( "That NPC is too far away." ), static_cast<int>( m_info ) );
        return true;
    }
    npc *av = av_session_npc( in.sid );
    if( av == nullptr ) {
        return true;
    }
    const tripoint_bub_ms p = av->pos_bub() +
                              tripoint_rel_ms( in.args[0], in.args[1], 0 );
    Creature *cr = get_creature_tracker().creature_at( p );
    npc *other = dynamic_cast<npc *>( cr );
    const int idx = in.args[2];
    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
        std::fprintf( f, "trade request sid=%d action=%s dx=%d dy=%d idx=%d "
                      "npc=%s npc_id=%d cached_id=%d items=%d\n",
                      in.sid, in.action.c_str(), in.args[0], in.args[1], idx,
                      other != nullptr ? other->get_name().c_str() : "none",
                      other != nullptr ? other->getID().get_value() : -1,
                      mp_trade_npc_id[in.sid],
                      static_cast<int>( mp_trade_items[in.sid].size() ) );
        std::fclose( f );
    }
    if( other == nullptr || other == av ||
        mp_trade_npc_id[in.sid] != other->getID().get_value() ||
        idx < 0 || idx >= static_cast<int>( mp_trade_items[in.sid].size() ) ) {
        return true;
    }
    const mp_trade_entry entry = mp_trade_items[in.sid][idx];
    const int max_amount = entry.charge ? entry.count : 1;
    const int amount = std::clamp(
                           in.args.size() >= 4 ? in.args[3] : 1, 1, max_amount );
    Character &carrier = in.action == "trade_buy" ? *other : *av;
    const item_location trade_loc = mp_find_character_uid( carrier, entry.uid );
    if( !trade_loc ) {
        netplay::host_send_event_to_sid(
            in.sid, fork_text( "That item moved. Reopen the trade." ),
            static_cast<int>( m_bad ) );
        mp_send_trade_list( in.sid, *av, *other,
                            in.action == "trade_buy" ? 0 : 1 );
        return true;
    }
    if( in.action == "trade_buy" ) {
        const int price = npc_trading::adjusted_price(
                              trade_loc.get_item(), amount, *av, *other );
        const int credit_used = std::min( price, mp_trade_credit[in.sid] );
        const int pay = price - credit_used;
        if( pay > 0 && av->cash < pay ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "trade buy sid=%d price=%d pay=%d credit=%d cash=%d result=no_money\n",
                              in.sid, price, pay, credit_used, av->cash );
                std::fclose( f );
            }
            netplay::host_send_event_to_sid(
                in.sid, fork_text( "You don't have enough money." ),
                static_cast<int>( m_bad ) );
        } else {
            item gift;
            if( !mp_take_item_part( *other, trade_loc, amount, gift ) ) {
                netplay::host_send_event_to_sid(
                    in.sid, fork_text( "That item moved. Reopen the trade." ),
                    static_cast<int>( m_bad ) );
            } else {
                gift.set_owner( *av );
                av->i_add_or_drop( gift );
                mp_trade_credit[in.sid] -= credit_used;
                av->cash -= pay;
                other->cash += pay;
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "trade buy sid=%d price=%d pay=%d credit=%d cash=%d result=ok\n",
                                  in.sid, price, pay, credit_used, av->cash );
                    std::fclose( f );
                }
                netplay::host_send_event_fmt_to_sid(
                    in.sid, "You buy %s for %s.",
                    { "\x02I" + gift.typeId().str(), format_money( price ) },
                    static_cast<int>( m_good ) );
            }
        }
        mp_send_trade_list( in.sid, *av, *other, 0 );
    } else {
        const int price = npc_trading::adjusted_price(
                              trade_loc.get_item(), amount, *other, *av );
        if( price > 0 && other->cash < price ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "trade sell sid=%d price=%d npc_cash=%d cash=%d result=no_money\n",
                              in.sid, price, other->cash, av->cash );
                std::fclose( f );
            }
            netplay::host_send_event_to_sid(
                in.sid, fork_text( "The trader doesn't have enough money." ),
                static_cast<int>( m_bad ) );
        } else {
            item gift;
            if( !mp_take_item_part( *av, trade_loc, amount, gift ) ) {
                netplay::host_send_event_to_sid(
                    in.sid, fork_text( "That item moved. Reopen the trade." ),
                    static_cast<int>( m_bad ) );
            } else {
                gift.set_owner( *other );
                other->i_add( gift );
                av->cash += price;
                other->cash -= price;
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "trade sell sid=%d price=%d npc_cash=%d cash=%d result=ok\n",
                                  in.sid, price, other->cash, av->cash );
                    std::fclose( f );
                }
                netplay::host_send_event_fmt_to_sid(
                    in.sid, "You sell %s for %s.",
                    { "\x02I" + gift.typeId().str(), format_money( price ) },
                    static_cast<int>( m_good ) );
            }
        }
        mp_send_trade_list( in.sid, *av, *other, 1 );
    }
    av_send_status( in.sid );
    return true;
}

/// DDA MP v4.0a-290: typed command registry. New actions register here and
/// are dispatched before the legacy if-chain; the chain shrinks as handlers
/// move over. The caller already holds the session region/prompt scopes.
std::unordered_map<std::string, mp_intent_handler> &mp_intent_registry()
{
    static std::unordered_map<std::string, mp_intent_handler> registry = [] {
        std::unordered_map<std::string, mp_intent_handler> r;
        r.emplace( "help", []( const netplay::intent_request &in ) {
            npc *av = av_session_npc( in.sid );
            if( av != nullptr ) {
                host_help_nearby( *av );
                av_send_status( in.sid );
            }
            return true;
        } );
        // DDA MP v4.0a-290 test command: proves registry dispatch and the
        // trailing command_id without touching game state.
        r.emplace( "test.registry", []( const netplay::intent_request &in ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                std::fprintf( f, "registry ok sid=%d cmd=%u action=%s\n",
                              in.sid, in.command_id, in.action.c_str() );
                std::fclose( f );
            }
            netplay::host_send_event_to_sid( in.sid, "registry ok",
                                             static_cast<int>( m_info ) );
            return true;
        } );
        for( const char *id : { "vehicle_release", "vehicle_handbrake",
                                "vehicle_toggle_tracking", "vehicle_horn" } ) {
            r.emplace( id, mp_cmd_vehicle_control );
        }
        r.emplace( "vehicle_menu", mp_cmd_vehicle_menu );
        r.emplace( "vehicle_menu_here", mp_cmd_vehicle_menu_here );
        r.emplace( "examine_at", mp_cmd_examine_at );
        r.emplace( "vehicle_use_tool", mp_cmd_vehicle_use_tool );
        r.emplace( "vehicle_tool_attach", mp_cmd_vehicle_tool_attach );
        r.emplace( "vehicle_smart_engine", mp_cmd_vehicle_smart_engine );
        r.emplace( "vehicle_turret_reload", mp_cmd_vehicle_turret_reload );
        r.emplace( "vehicle_turret_fire", mp_cmd_vehicle_turret_fire );
        r.emplace( "vehicle_activate_eoc", mp_cmd_vehicle_activate_eoc );
        r.emplace( "test_vehicle_utility", mp_cmd_test_vehicle_utility );
        r.emplace( "manifest_check", mp_cmd_manifest_check );
        r.emplace( "test_prompt_chain", mp_cmd_test_prompt_chain );
        r.emplace( "test_direction_prompt", mp_cmd_test_direction_prompt );
        r.emplace( "test_tiedown_verify", mp_cmd_test_tiedown_verify );
        r.emplace( "test_harness_verify", mp_cmd_test_harness_verify );
        r.emplace( "test_capture_verify", mp_cmd_test_capture_verify );
        r.emplace( "test_bikerack_verify", mp_cmd_test_bikerack_verify );
        r.emplace( "test_pet_verify", mp_cmd_test_pet_verify );
        r.emplace( "test_item_menu_verify", mp_cmd_test_item_menu_verify );
        r.emplace( "test_npc_verify", mp_cmd_test_npc_verify );
        r.emplace( "trade_native", mp_cmd_trade_native );
        r.emplace( "test_trade_remote_setup", mp_cmd_test_trade_remote_setup );
        r.emplace( "test_trade_remote_verify", mp_cmd_test_trade_remote_verify );
        r.emplace( "trade_commit", mp_cmd_trade_commit );
        r.emplace( "test_trade_verify", mp_cmd_test_trade_verify );
        r.emplace( "test_trade_buy_verify", mp_cmd_test_trade_buy_verify );
        r.emplace( "test_char_parity_prep", mp_cmd_test_char_parity_prep );
        r.emplace( "test_char_parity_identify", mp_cmd_test_char_parity_identify );
        r.emplace( "test_char_parity_verify", mp_cmd_test_char_parity_verify );
        r.emplace( "mission_ui", mp_cmd_mission_ui );
        r.emplace( "test_mission_ui_spawn", mp_cmd_test_mission_ui_spawn );
        r.emplace( "vehicle_autopilot", mp_cmd_vehicle_autopilot );
        r.emplace( "test_autopilot_verify", mp_cmd_test_autopilot_verify );
        r.emplace( "test_cargo_pickup_list", mp_cmd_test_cargo_pickup_list );
        r.emplace( "test_cargo_pickup_verify", mp_cmd_test_cargo_pickup_verify );
        r.emplace( "test_travel_drive_setup", mp_cmd_test_travel_drive_setup );
        r.emplace( "test_travel_drive_verify", mp_cmd_test_travel_drive_verify );
        r.emplace( "vehicle_menu_select", []( const netplay::intent_request &in ) {
            if( in.args.size() >= 2 ) {
                mp_execute_vehicle_menu( in.sid, in.args[0], in.args[1] );
            }
            return true;
        } );
        r.emplace( "vehicle_engine_menu", mp_cmd_vehicle_engine_menu );
        r.emplace( "vehicle_engine_toggle", []( const netplay::intent_request &in ) {
            if( in.args.size() >= 2 ) {
                mp_toggle_engine( in.sid, in.args[0], in.args[1] );
            }
            return true;
        } );
        r.emplace( "vehicle_info", mp_cmd_vehicle_info );
        r.emplace( "vehicle_rename", mp_cmd_vehicle_rename );
        r.emplace( "vehicle_relabel", mp_cmd_vehicle_relabel );
        r.emplace( "vehicle_remove", mp_cmd_vehicle_remove );
        r.emplace( "vehicle_mend", mp_cmd_vehicle_mend );
        r.emplace( "vehicle_siphon", mp_cmd_vehicle_siphon );
        r.emplace( "vehicle_faucet_fill", mp_cmd_vehicle_faucet_fill );
        r.emplace( "vehicle_lockpick", mp_cmd_vehicle_lockpick );
        r.emplace( "vehicle_unload", mp_cmd_vehicle_unload );
        r.emplace( "vehicle_shape", mp_cmd_vehicle_shape );
        r.emplace( "vehicle_crew", mp_cmd_vehicle_crew );
        r.emplace( "vehicle_install", mp_cmd_vehicle_install );
        r.emplace( "suicide", mp_cmd_suicide );
        r.emplace( "sort_armor", mp_cmd_sort_armor );
        r.emplace( "movement_mode", mp_cmd_movement_mode );
        r.emplace( "zones", mp_cmd_zones );
        r.emplace( "zones_commit", mp_cmd_zones_commit );
        r.emplace( "test_zones_verify", mp_cmd_test_zones_verify );
        r.emplace( "test_uid_split", mp_cmd_test_uid_split );
        r.emplace( "test_save_maps", mp_cmd_test_save_maps );
        r.emplace( "test_mission_rebind", mp_cmd_test_mission_rebind );
        r.emplace( "test_body_setup", mp_cmd_test_body_setup );
        r.emplace( "test_body_verify", mp_cmd_test_body_verify );
        r.emplace( "test_multi_field", mp_cmd_test_multi_field );
        r.emplace( "test_frame_invalidate", mp_cmd_test_frame_invalidate );
        r.emplace( "test_item_state", mp_cmd_test_item_state );
        r.emplace( "test_item_contents", mp_cmd_test_item_contents );
        r.emplace( "item_json", mp_cmd_item_json );
        r.emplace( "vehicle_json", mp_cmd_vehicle_json );
        r.emplace( "test_vehicle_extra", mp_cmd_test_vehicle_extra );
        r.emplace( "test_vehicle_extra_destroy", mp_cmd_test_vehicle_extra_destroy );
        r.emplace( "test_creature_state", mp_cmd_test_creature_state );
        r.emplace( "test_multiclient_verify", mp_cmd_test_multiclient_verify );
        r.emplace( "grab", mp_cmd_grab );
        for( const char *id : { "grab_release", "test_grab_start", "test_grab_drag" } ) {
            r.emplace( id, mp_cmd_grab_test );
        }
        for( const char *id : { "haul_toggle", "haul_here", "haul_stop",
                                "autohaul_on", "autohaul_off" } ) {
            r.emplace( id, mp_cmd_haul );
        }
        r.emplace( "smash", mp_cmd_smash );
        r.emplace( "reach_attack", mp_cmd_reach_attack );
        r.emplace( "use_winch", mp_cmd_use_winch );
        r.emplace( "butcher", mp_cmd_butcher );
        r.emplace( "construct", mp_cmd_construct );
        r.emplace( "workout", mp_cmd_workout );
        r.emplace( "vehicle_parts", mp_cmd_vehicle_parts );
        r.emplace( "test_vehicle_parts", mp_cmd_vehicle_parts );
        r.emplace( "vehicle_repair", mp_cmd_vehicle_repair );
        r.emplace( "test_vehicle_repair", mp_cmd_vehicle_repair );
        r.emplace( "vehicle_refuel", mp_cmd_vehicle_refuel );
        r.emplace( "test_vehicle_refuel", mp_cmd_vehicle_refuel );
        r.emplace( "pick_style", mp_cmd_pick_style );
        r.emplace( "default_ammo", mp_cmd_default_ammo );
        r.emplace( "recraft", mp_cmd_recraft );
        r.emplace( "craft", mp_cmd_craft );
        r.emplace( "craft.all", mp_cmd_craft );
        r.emplace( "test_spell_cast", mp_cmd_test_spell_cast );
        r.emplace( "test_int_prompt", mp_cmd_test_int_prompt );
        r.emplace( "test_prompt_timeout", mp_cmd_test_prompt_timeout );
        r.emplace( "cast_spell", mp_cmd_cast_spell );
        r.emplace( "mission_journal", mp_cmd_mission_journal );
        r.emplace( "autoattack", mp_cmd_autoattack );
        r.emplace( "fire", mp_cmd_fire );
        r.emplace( "chat", mp_cmd_chat );
        r.emplace( "talk_npc", mp_cmd_talk_npc );
        r.emplace( "dialogue_choice", mp_cmd_dialogue_choice );
        r.emplace( "mission_offers", mp_cmd_mission_offers );
        r.emplace( "mission_accept", mp_cmd_mission_accept );
        r.emplace( "mission_turnin_list", mp_cmd_mission_turnin_list );
        r.emplace( "mission_turnin", mp_cmd_mission_turnin );
        r.emplace( "travel_start", mp_cmd_travel_start );
        r.emplace( "trade_list", mp_cmd_trade_list );
        r.emplace( "trade_buy", mp_cmd_trade );
        r.emplace( "trade_sell", mp_cmd_trade );
        return r;
    }();
    return registry;
}
} // namespace

static bool mp_intent_needs_anchor( const std::string &action )
{
    static const std::set<std::string> spatial = {
        "examine_at", "talk_npc", "chat", "trade_native", "trade_list",
        "trade_commit", "trade_buy", "trade_sell", "mission_offers",
        "mission_accept", "mission_turnin_list", "mission_turnin",
        "vehicle_menu", "vehicle_menu_select", "vehicle_info", "vehicle_rename",
        "vehicle_relabel", "vehicle_remove", "vehicle_mend", "vehicle_siphon",
        "vehicle_faucet_fill", "vehicle_lockpick", "vehicle_unload",
        "vehicle_shape", "vehicle_crew", "vehicle_install", "vehicle_autopilot",
        "vehicle_control", "vehicle_menu_here", "vehicle_parts",
        "vehicle_repair", "vehicle_refuel", "vehicle_use_tool",
        "vehicle_smart_engine", "vehicle_turret_reload", "vehicle_turret_fire",
        "vehicle_activate_eoc", "vehicle_engine_menu", "vehicle_engine_toggle",
        "travel_start", "pickup", "smash", "fire",
        "autoattack", "butcher", "craft", "craft.all", "recraft", "grab"
    };
    return spatial.find( action ) != spatial.end();
}

void host_pump_intents()
{
    host_region_sync();
    netplay::intent_request in;
    bool mp_any_intent = false;
    static std::unordered_map<int, uint32_t> mp_last_command_id;
    for( int budget = 0; budget < 8; budget++ ) {
        if( !netplay::host_pop_intent( in ) ) {
            break;
        }
        mp_any_intent = true;
        // DDA MP v4.0a-290: drop exact duplicate resends from the same session.
        if( in.command_id != 0 ) {
            uint32_t &last = mp_last_command_id[in.sid];
            if( in.command_id == last ) {
                continue;
            }
            last = in.command_id;
        }
        // DDA MP v4.0a-360: reject a spatial intent built for a tile the
        // client's avatar no longer occupies on the host.
        if( in.has_anchor && mp_intent_needs_anchor( in.action ) ) {
            npc *anchor_av = av_session_npc( in.sid );
            if( anchor_av == nullptr ||
                anchor_av->pos_abs().x() != in.anchor_x ||
                anchor_av->pos_abs().y() != in.anchor_y ||
                anchor_av->pos_abs().z() != in.anchor_z ) {
                netplay::host_send_event_to_sid(
                    in.sid, fork_text( "The world changed. Try that again." ),
                    static_cast<int>( m_info ) );
                if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                    std::fprintf( f,
                                  "intent stale sid=%d action=%s anchor=%d,%d,%d\n",
                                  in.sid, in.action.c_str(), in.anchor_x,
                                  in.anchor_y, in.anchor_z );
                    std::fclose( f );
                }
                // DDA MP v4.0a-362: a rejected stale order still ends this
                // session's turn. Otherwise the strict round gate waits for
                // an order that will never arrive and freezes the world.
                av_mark_acted( in.sid );
                continue;
            }
        }
        // DDA MP v4.0a-142: intents are handled in the requesting session's
        // region (the map-bound ones would otherwise run against the host).
        region_scope scope( in.sid );
        mp_prompt_scope mp_ps( in.sid );
        if( const auto it = mp_intent_registry().find( in.action );
            it != mp_intent_registry().end() ) {
            it->second( in );
            continue;
        }

        // DDA MP v4.0a-297: every known intent is registered above; this is
        // the unknown-action fallback.
        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
            std::fprintf( f, "intent unhandled sid=%d action=%s args=%d\n",
                          in.sid, in.action.c_str(), static_cast<int>( in.args.size() ) );
            std::fclose( f );
        }
        netplay::host_send_event_to_sid(
            in.sid, string_format( _( "The action \"%s\" is not available to netplay clients yet." ),
                                   in.action ),
            static_cast<int>( m_info ) );
    }
    if( mp_any_intent ) {
        mp_mark_host_view_dirty();
    }
    // DDA MP v4.0a-357 test: save outside every region scope so the save fold
    // owns the whole region lifetime.
    if( mp_test_save_pending ) {
        mp_test_save_pending = false;
        const int sid = mp_test_save_sid;
        const bool ok = g->save();
        if( ok ) {
            mp_test_save_done = true;
        }
        if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
            std::fprintf( f, "test save maps sid=%d ok=%d regions=%d\n",
                          sid, ok ? 1 : 0,
                          static_cast<int>( host_session_count() ) );
            std::fclose( f );
        }
        npc *av = av_session_npc( sid );
        if( av != nullptr ) {
            netplay::host_send_event_to_sid(
                sid, string_format( "test save ok=%d", ok ? 1 : 0 ),
                static_cast<int>( m_info ) );
            av_send_status( sid );
            av_send_session_picture( sid, av->pos_bub(), av );
            if( !netplay::host_avatar_keys_pending() ) {
                g->mp_anchor_map_on( get_avatar() );
            }
        }
    }
}

/* DDA MP v4.0a-216: a session avatar died; inform its client immediately so
 * the death screen and character creation do not depend on a world turn. */
void host_notify_avatar_death( int npc_id )
{
    if( !host_is_running() || npc_id <= 0 ) {
        return;
    }
    for( const auto &entry : av_sid_to_npc ) {
        if( entry.second != npc_id ) {
            continue;
        }
        const int sid = entry.first;
        if( av_death_notified[sid] ) {
            return;
        }
        av_death_notified[sid] = true;
        clear_session_missions_for( npc_id );
        clear_vehicle_follow_targets_for( character_id( npc_id ) );
        netplay::host_send_event_to_sid(
            sid, netplay::fork_text( "You have died." ),
            netplay::EVENT_DEATH );
        if( mp_diag_enabled() ) {
            if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "death notify sid=%d npc=%d\n", sid, npc_id );
                std::fclose( f );
            }
        }
        return;
    }
}

/* DDA MP v4.0a-7: called at the end of every host world turn. A fresh round
 * starts: every session may act again, so clear the per-session "acted" marks
 * and lift their waiting hints. */
void host_note_world_turn()
{
    if( !host_is_running() || host_session_count() == 0 ) {
        return;
    }
    host_region_sync();
    host_clear_auto_turn();
    host_pump_help();
    mp_round_start = std::chrono::steady_clock::now();
    mp_host_input_done = false;
    if( mp_diag_enabled() ) {
        if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
            std::fprintf( f, "round complete sessions=%d\n",
                          static_cast<int>( host_session_ids().size() ) );
            std::fclose( f );
        }
    }
    av_acted_since_tick.clear();
    // Move points of an avatar that is outside the bubble (the usual case
    // between its own steps) are not refilled by the vanilla NPC turn pass,
    // so pay its one turn of speed here вЂ” exactly like Character::process_turn
    // does for a processed NPC, and only when it wasn't processed already.
    for( int sid : netplay::host_session_ids() ) {
        npc *av = nullptr;
        bool in_bubble = false;
        {
            const auto sid_it = av_sid_to_npc.find( sid );
            if( sid_it != av_sid_to_npc.end() ) {
                shared_ptr_fast<npc> npc_ptr = av_find_npc( sid_it->second );
                if( npc_ptr && av_npc_alive( npc_ptr ) && !npc_ptr->is_dead() ) {
                    av = npc_ptr.get();
                } else if( npc *raw = g->critter_by_id<npc>(
                               character_id( sid_it->second ) ) ) {
                    // DDA MP v4.0a-215: an avatar standing in the host's
                    // reality bubble lives in the creature tracker and is
                    // temporarily absent from the overmap buffer, so the
                    // lookup above misses it. The engine already ran its
                    // turn pass; only the move pool needs refilling.
                    if( !raw->is_dead() ) {
                        av = raw;
                        in_bubble = true;
                    }
                }
            }
        }
        if( av != nullptr ) {
            // DDA MP v4.0a-142: the turn pass and the status push run in the
            // avatar's region (a split region has its own map and creatures).
            region_scope scope( sid );
            // Activity/EOC internals still call get_player_character().
            mp_player_character_scope player_scope( *av );
            // DDA MP v4.0a-345: the vanilla NPC pass skips netplay avatars
            // (do_turn.cpp) and disconnected avatars must stay frozen. Run the
            // base Character pass here for every bound session avatar, whether
            // it is inside the host bubble or outside it, with the bubble
            // anchored on the avatar so map-bound needs/effects are correct.
            g->mp_anchor_map_on( *av, true );
            av->Character::process_turn();
            av_speed_cache[sid] = av->get_speed();
            // Exactly one turn of move points, never an accumulated stock.
            av_move_pool[sid] = av_speed_cache[sid];
            av->set_moves( av_move_pool[sid] );
            if( netplay::mp_diag_enabled() ) {
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "refill sid=%d speed=%d base=%d bonus=%d pool=%d bubbled=%d\n",
                                  sid, av->get_speed(), av->get_speed_base(),
                                  av->get_speed_bonus(), av_move_pool[sid],
                                  in_bubble ? 1 : 0 );
                    std::fclose( f );
                }
            }
            // DDA MP v4.0a-218: advance the avatar's activity. The bubble is
            // anchored on the avatar above, so map-bound activities (repair,
            // construction, disassembly) are safe as well; engine activity
            // code may pop dialogs, so prompts stay suppressed.
            if( av->activity ) {
                mp_prompt_scope mp_ps( sid );
                mp_quiet_remote_data quiet;
                av->process_activity();
                // Mirror the activity's move cost into the session pool. The
                // engine spends the avatar's moves, but the pool is what the
                // round gate reads; leaving it at full speed made the host
                // wait for an extra order every time a long activity ended.
                av_move_pool[sid] = std::max( 0, av->get_moves() );
                if( av_repair_pending[sid] && av->activity.is_null() ) {
                    av_repair_pending[sid] = false;
                    if( netplay::mp_diag_enabled() ) {
                        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                            std::fprintf( f, "vehicle repair done sid=%d\n", sid );
                            std::fclose( f );
                        }
                    }
                }
                if( av_construct_pending.count( sid ) > 0 && av->activity.is_null() ) {
                    const tripoint_bub_ms cp = av_construct_pending[sid];
                    av_construct_pending.erase( sid );
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                        std::fprintf( f,
                                      "test construct done sid=%d at=%d,%d ter=%s furn=%s partial=%d\n",
                                      sid, cp.x(), cp.y(), get_map().ter( cp ).id().str().c_str(),
                                      get_map().furn( cp ).id().str().c_str(),
                                      get_map().partial_con_at( cp ) != nullptr ? 1 : 0 );
                        std::fclose( f );
                    }
                }
            }
            // DDA MP v4.0a-357: session avatars are skipped by the vanilla
            // NPC pass, which is the only caller of npc_update_body() /
            // review_rest(). Without this they never heal, never freeze or
            // get wet, and their morale can freeze in a split region.
            if( !av->is_dead() ) {
                av->npc_update_body();
                av->review_rest();
                if( host_session_region_split( sid ) &&
                    calendar::once_every( 1_minutes ) ) {
                    av->update_morale();
                    av->check_and_recover_morale();
                }
                // Missions assigned to this avatar are evaluated against this
                // avatar, not the host (mission::process_all skips them).
                mp_mission_player_scope mission_scope( *av );
                const std::vector<mission *> missions = session_missions_for( *av );
                for( mission *m : missions ) {
                    if( m != nullptr ) {
                        m->process( *av );
                    }
                }
            }
            // DDA MP v4.0a-8/9: refresh the client's status payloads.
            av_send_status( sid );
        } else {
            // DDA MP v4.0a-215: the NPC can be unresolvable for one turn while
            // the bubble is anchored elsewhere. Refill from the cached speed so
            // the client is not locked out of the next round.
            const auto cache_it = av_speed_cache.find( sid );
            if( cache_it != av_speed_cache.end() ) {
                av_move_pool[sid] = cache_it->second;
                if( netplay::mp_diag_enabled() ) {
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f, "refill sid=%d cached=%d (avatar not found)\n",
                                      sid, cache_it->second );
                        std::fclose( f );
                    }
                }
            }
            bool dead = false;
            const auto sid_it = av_sid_to_npc.find( sid );
            if( sid_it != av_sid_to_npc.end() ) {
                // Check both stores: a session avatar inside the host bubble
                // lives in the creature tracker and can be missing from the
                // overmap buffer, which used to swallow the death notice.
                shared_ptr_fast<npc> npc_ptr = av_find_npc( sid_it->second );
                if( npc_ptr ) {
                    dead = npc_ptr->is_dead();
                } else if( npc *raw = g->critter_by_id<npc>(
                               character_id( sid_it->second ) ) ) {
                    dead = raw->is_dead();
                }
            }
            if( dead ) {
                // DDA MP v4.0a-130/216: tell the session once; the client
                // shows the single-player death screen and creates a new
                // character without reconnecting.
                if( !av_death_notified[sid] ) {
                    av_death_notified[sid] = true;
                    netplay::host_send_event_to_sid(
                        sid, netplay::fork_text( "You have died." ),
                        netplay::EVENT_DEATH );
                }
            }
        }
        av_waiting_for_turn[sid] = false;
        netplay::host_send_hover_to_sid( sid, "" );
    }
    // DDA MP v4.0a-80: the loop above anchored the reality bubble on every
    // session avatar in turn. Hand it back to the host player before the host
    // draws its own screen, or the host view would stay centred on the last
    // client.
    g->mp_anchor_map_on( get_avatar() );
}

/* DDA MP v4.0a-7: strict turn parity вЂ” the host may spend its turn only after
 * every bound client gave its order. No grace: waiting is exactly the point
 * (the host sees "waiting for other players..." while the world stands). */
bool host_turn_blocked()
{
    if( !host_is_running() || host_session_count() == 0 ) {
        return false;
    }
    return !av_all_acted();
}

void host_mark_input_done()
{
    mp_host_input_done = true;
}

bool host_input_done()
{
    return mp_host_input_done;
}

bool host_any_avatar_bound()
{
    return !av_sid_to_npc.empty();
}

bool host_any_active_client()
{
    for( const auto &entry : av_sid_to_npc ) {
        if( host_session_afk( entry.first ) ) {
            continue;
        }
        // DDA MP v4.0a-218: a sleeping or busy avatar still needs world turns
        // for its activity/sleep to progress, so it counts as active here.
        // Only AFK sessions (long wait) are excluded.
        const npc *av = av_session_npc( entry.first );
        if( av == nullptr ) {
            continue;
        }
        return true;
    }
    return false;
}

bool host_round_done()
{
    if( !host_is_running() || host_session_count() == 0 ) {
        return true;
    }
    // DDA MP test hook: keep the round open so the finished-order gate can be
    // exercised with a single client. A real round stays open while another
    // player has not acted; WAIT + a direction key then must not move.
    if( const char *hold_round = std::getenv( "DDA_MP_TEST_HOLD_ROUND" );
        hold_round != nullptr && hold_round[0] != '\0' ) {
        return false;
    }
    if( mp_diag_enabled() ) {
        static int mp_gate_logs = 0;
        if( mp_gate_logs++ % 10 == 0 ) {
            std::string s = string_format( "gate cin=%d lw=%d",
                                           mp_host_input_done ? 1 : 0,
                                           netplay::long_wait_active() ? 1 : 0 );
            for( const auto &entry : av_sid_to_npc ) {
                const auto it = av_move_pool.find( entry.first );
                s += string_format( " sid%d pool=%d afk=%d", entry.first,
                                    it == av_move_pool.end() ? -999 : it->second,
                                    host_session_afk( entry.first ) ? 1 : 0 );
            }
            if( std::FILE *f = mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "%s\n", s.c_str() );
                std::fclose( f );
            }
        }
    }
    // DDA MP v4.0a-157: the host must give input in this round too. Without
    // this, a host with no action points (prone/lying) was treated as done and
    // a moving client closed a world turn on every step, making time race.
    // Long wait and long activities are explicit exceptions.
    if( !mp_host_input_done && !netplay::long_wait_active() ) {
        avatar &host_u = get_avatar();
        if( !host_u.has_effect( effect_sleep ) && host_u.activity.is_null() &&
            !netplay::is_helping_anyone( &host_u ) ) {
            return false;
        }
    }
    // The host input pass has finished (or it is excluded above).
    for( const auto &entry : av_sid_to_npc ) {
        const int sid = entry.first;
        if( host_session_afk( sid ) ) {
            continue;
        }
        const npc *npc_ptr = av_session_npc( sid );
        if( npc_ptr == nullptr || npc_ptr->is_dead() ) {
            continue;
        }
        if( npc_ptr->has_effect( effect_sleep ) || !npc_ptr->activity.is_null() ) {
            continue;
        }
        // DDA MP v4.0a-174: helping is an order too.
        if( netplay::is_helping_anyone( npc_ptr ) ) {
            continue;
        }
        // DDA MP v4.0a-214: strict parity - a client that gave no order this
        // round keeps the world waiting, exactly like the host's own turn.
        // No pool entry yet means the client has not spent anything this
        // round; a positive pool means it still has actions left.
        const auto it = av_move_pool.find( sid );
        if( it == av_move_pool.end() || it->second > 0 ) {
            return false;
        }
    }
    return true;
}

bool host_consume_auto_turn()
{
    // DDA MP v4.0a-214: intentionally not called. Turn parity is strict: the
    // host's own order is required, so an idle host keeps the world waiting
    // together with any idle client. Kept for the AFK/long-wait experiments.
    const bool blocked = host_turn_blocked();
    const bool flag = mp_client_finished_order;
    if( !flag ) {
        return false;
    }
    // Only when the whole round is ready; otherwise the flag stays pending
    // for the moment the last client gives its order.
    if( blocked ) {
        return false;
    }
    mp_client_finished_order = false;
    return true;
}

void host_clear_auto_turn()
{
    mp_client_finished_order = false;
}

} // namespace netplay





