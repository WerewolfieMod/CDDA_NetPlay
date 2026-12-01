#include "do_turn.h"

#if defined(EMSCRIPTEN)
#include <emscripten.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <ratio>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "action.h"
#include "activity_type.h"
#include "avatar.h"
#include "bionics.h"
#include "cached_options.h"
#include "calendar.h"
#ifdef TILES
#include "cata_imgui.h"
#endif
#include "netplay/netplay.h"
#include "netplay/netplay_region.h"
#include "cata_variant.h"
#include "craft_reservation.h"
#include "clzones.h"
#include "coordinates.h"
#include "debug.h"
#include "debug_capture.h"
#include "enums.h"
#include "event.h"
#include "event_bus.h"
#include "explosion.h"
#include "field.h"
#include "game.h"
#include "game_constants.h"
#include "gamemode.h"
#include "help.h"
#include "input.h"
#include "input_context.h"
#include "item.h"
#include "item_wakeup.h"
#include "magic_enchantment.h"
#include "map.h"
#include "map_iterator.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "mapdata.h"
#include "memorial_logger.h"
#include "messages.h"
#include "mission.h"
#include "monster.h"
#include "mtype.h"
#include "music.h"
#include "npc.h"
#include "netplay/netplay.h"
#include "options.h"
#include "output.h"
#include "overmapbuffer.h"
#include "pimpl.h"
#include "player_activity.h"
#include "point.h"
#include "popup.h"
#include "rng.h"
#include "scent_map.h"
#include "sdlsound.h"
#if defined(TILES)
#   include "sdltiles.h" // tilecontext (draw cache invalidation)
#   include "sdl_wrappers.h" // SDL_PumpEvents (keep the window responsive)
#endif
#include "simple_pathfinding.h"
#include "sounds.h"
#include "stats_tracker.h"
#include "string_formatter.h"
#include "timed_event.h"
#include "translations.h"
#include "type_id.h"
#include "uilist.h"
#include "ui_manager.h"
#include "units.h"
#include "vehicle.h"
#include "vpart_position.h"
#include "weather.h"
#include "worldfactory.h"

static const activity_id ACT_AUTODRIVE( "ACT_AUTODRIVE" );
static const activity_id ACT_FIRSTAID( "ACT_FIRSTAID" );
static const activity_id ACT_MIGRATION_CANCEL( "ACT_MIGRATION_CANCEL" );
static const activity_id ACT_OPERATION( "ACT_OPERATION" );

static const bionic_id bio_alarm( "bio_alarm" );

static const efftype_id effect_controlled( "controlled" );
static const efftype_id effect_npc_suspend( "npc_suspend" );
static const efftype_id effect_ridden( "ridden" );
static const efftype_id effect_sleep( "sleep" );

static const event_statistic_id event_statistic_last_words( "last_words" );

static const json_character_flag json_flag_NO_SCENT( "NO_SCENT" );

static const trait_id trait_HAS_NEMESIS( "HAS_NEMESIS" );

#if defined(__ANDROID__)
extern std::map<std::string, std::list<input_event>> quick_shortcuts_map;
extern bool add_best_key_for_action_to_quick_shortcuts( action_id action,
        const std::string &category, bool back );
#endif

#define dbg(x) DebugLog((x),D_GAME) << __FILE__ << ":" << __LINE__ << ": "

namespace turn_handler
{
bool cleanup_at_end()
{
    // DDA MP v4.0a-357: quitting, dying, or quickloading must end the network
    // session cleanly: send BYE, close the sockets, fold split regions, and
    // drop every sid-to-avatar/mission/item binding before the world changes.
    netplay::host_stop();
    avatar &u = get_avatar();
    if( g->uquit == QUIT_DIED || g->uquit == QUIT_SUICIDE ) {
        // Put (non-hallucinations) into the overmap so they are not lost.
        for( monster &critter : g->all_monsters() ) {
            g->despawn_monster( critter );
        }
        // if player has "hunted" trait, remove their nemesis monster on death
        if( u.has_trait( trait_HAS_NEMESIS ) ) {
            overmap_buffer.remove_nemesis();
        }
        // Reset NPC factions and disposition
        g->reset_npc_dispositions();
        // Save the factions', missions and set the NPC's overmap coordinates
        // Npcs are saved in the overmap.
        g->save_factions_missions_npcs(); //missions need to be saved as they are global for all saves.

        // and the overmap, and the local map.
        g->save_maps(); //Omap also contains the npcs who need to be saved.

        //save achievements entry
        g->save_achievements();

        g->death_screen();
        std::chrono::seconds time_since_load =
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - g->time_of_last_load );
        std::chrono::seconds total_time_played = g->time_played_at_last_load + time_since_load;
        get_event_bus().send<event_type::game_over>( total_time_played );
        // Struck the save_player_data here to forestall Weirdness
        g->move_save_to_graveyard();
        g->write_memorial_file( g->stats().value_of( event_statistic_last_words )
                                .get<cata_variant_type::string>() );
        get_memorial().clear();
        std::vector<std::string> characters = g->list_active_saves();
        // remove current player from the active characters list, as they are dead
        std::vector<std::string>::iterator curchar = std::find( characters.begin(),
                characters.end(), u.get_save_id() );
        if( curchar != characters.end() ) {
            characters.erase( curchar );
        }

        if( characters.empty() ) {
            bool queryDelete = false;
            bool queryReset = false;

            if( get_option<std::string>( "WORLD_END" ) == "query" ) {
                bool decided = false;
                std::string buffer = _( "Warning: NPC interactions and some other global flags "
                                        "will not all reset when starting a new character in an "
                                        "already-played world.  This can lead to some strange "
                                        "behavior.\n\n"
                                        "Are you sure you wish to keep this world?"
                                      );

                while( !decided ) {
                    uilist smenu;
                    smenu.allow_cancel = false;
                    smenu.addentry( 0, true, 'r', "%s", _( "Reset world" ) );
                    smenu.addentry( 1, true, 'd', "%s", _( "Delete world" ) );
                    smenu.addentry( 2, true, 'k', "%s", _( "Keep world" ) );
                    smenu.query();

                    switch( smenu.ret ) {
                        case 0:
                            queryReset = true;
                            decided = true;
                            break;
                        case 1:
                            queryDelete = true;
                            decided = true;
                            break;
                        case 2:
                            decided = query_yn( buffer );
                            break;
                    }
                }
            }

            if( queryDelete || get_option<std::string>( "WORLD_END" ) == "delete" ) {
                world_generator->delete_world( world_generator->active_world->world_name, true );

            } else if( queryReset || get_option<std::string>( "WORLD_END" ) == "reset" ) {
                world_generator->delete_world( world_generator->active_world->world_name, false );
            }
        } else if( get_option<std::string>( "WORLD_END" ) != "keep" ) {
            std::string tmpmessage;
            for( auto &character : characters ) {
                tmpmessage += "\n  ";
                tmpmessage += character;
            }
            popup( _( "World retained.  Characters remaining:%s" ), tmpmessage );
        }
        if( g->gamemode ) {
            g->gamemode = std::make_unique<special_game>(); // null gamemode or something..
        }
    }

    //Reset any offset due to driving
    g->set_driving_view_offset( point_rel_ms::zero );

    //clear all sound channels
    sfx::fade_audio_channel( sfx::channel::any, 300 );
    sfx::fade_audio_group( sfx::group::weather, 300 );
    sfx::fade_audio_group( sfx::group::time_of_day, 300 );
    sfx::fade_audio_group( sfx::group::context_themes, 300 );
    sfx::fade_audio_group( sfx::group::low_stamina, 300 );

    zone_manager::get_manager().clear();

    MAPBUFFER.clear();
    overmap_buffer.clear();

#if defined(__ANDROID__)
    quick_shortcuts_map.clear();
#endif
    return true;
}

} // namespace turn_handler

bool handle_key_blocking_activity()
{
    if( test_mode ) {
        return false;
    }
    avatar &u = get_avatar();
    const bool has_unfinished_activity = u.activity && (
            u.activity.id()->based_on() == based_on_type::NEITHER
            || u.activity.moves_left > 0 );
    if( has_unfinished_activity || u.has_destination() ) {
        input_context ctxt = get_default_mode_input_context();
        const std::string action = ctxt.handle_input( 0 );
        const bool got_key = !action.empty() && action != "TIMEOUT";
        bool refresh = true;
        if( action == "pause" ) {
            if( u.activity.is_interruptible_with_kb() ) {
                g->cancel_activity_query( _( "Confirm:" ) );
            }
        } else if( action == "zoom_in" ) {
            g->zoom_in();
            g->mark_main_ui_adaptor_resize();
        } else if( action == "zoom_out" ) {
            g->zoom_out();
            g->mark_main_ui_adaptor_resize();
        } else if( action == "player_data" ) {
            u.disp_info( true );
        } else if( action == "messages" ) {
            Messages::display_messages();
        } else if( action == "DISPLAY_HELP" ) {
            help_window hw;
            hw.show();
        } else if( action != "HELP_KEYBINDINGS" ) {
            refresh = false;
        }
        if( refresh ) {
            ui_manager::redraw();
            refresh_display();
        }
        return got_key;
    } else {
        // A host with no action points (prone/lying) still has to give input
        // for the round; any key counts as that input.
        input_context ctxt = get_default_mode_input_context();
        const std::string action = ctxt.handle_input( 0 );
        const bool got_key = !action.empty() && action != "TIMEOUT";
        refresh_display();
        inp_mngr.pump_events();
        return got_key;
    }
}

npc_turn_result process_npc_turn( map &m, npc &guy )
{
    npc_turn_result result;
    int turns = 0;
    int real_count = 0;
    const int count_limit = std::max( 10, guy.get_moves() / 64 );
    if( guy.is_mounted() ) {
        guy.check_mount_is_spooked();
    }
    m.creature_in_field( guy );
    if( !guy.has_effect( effect_npc_suspend ) ) {
        guy.process_turn();
    }
    while( !guy.is_dead() && ( !guy.in_sleep_state() ||
                               guy.activity.id() == ACT_OPERATION || guy.activity.id() == ACT_MIGRATION_CANCEL ) &&
           guy.get_moves() > 0 && turns < 10 ) {
        const int moves = guy.get_moves();
        const bool has_destination = guy.has_destination_activity();
        guy.move();
        if( moves == guy.get_moves() ) {
            // Count every time we exit npc::move() without spending any moves.
            real_count++;
            if( has_destination == guy.has_destination_activity() || real_count > count_limit ) {
                turns++;
            }
        }
        // Turn on debug mode when in infinite loop
        // It has to be done before the last turn, otherwise
        // there will be no meaningful debug output.
        if( turns == 9 ) {
            debugmsg( "NPC '%s' entered infinite loop, npc activity id: '%s'",
                      guy.get_name(), guy.activity.id().str() );
        }
    }

    // If we spun too long trying to decide what to do (without spending moves),
    // Invoke cognitive suspension to prevent an infinite loop.
    if( turns == 10 ) {
        add_msg( _( "%s faints!" ), guy.get_name() );
        guy.reboot();
        result.spun_out = true;
    }

    if( !guy.is_dead() ) {
        guy.npc_update_body();
        guy.review_rest();
    }
    return result;
}

namespace
{
void monmove()
{
    g->cleanup_dead();
    map &m = get_map();
    avatar &u = get_avatar();

    for( monster &critter : g->all_monsters() ) {
        if( !m.inbounds( critter.pos_abs() ) ) {
            continue;
        }
        const tripoint_bub_ms critter_pos = critter.pos_bub( m );

        // DDA MP v4.0a-359: monster AI and specials frequently call
        // get_player_character(). Pick the nearest player (host or a session
        // avatar) so a client standing next to a monster is the target, not a
        // host player on the other side of the bubble.
        Character *mp_nearest_player = &get_avatar();
        int mp_nearest_dist = rl_dist( critter.pos_abs(), mp_nearest_player->pos_abs() );
        for( int sid : netplay::host_session_ids() ) {
            npc *sav = netplay::host_session_avatar_npc( sid );
            if( sav == nullptr || sav->is_dead() ) {
                continue;
            }
            const int dist = rl_dist( critter.pos_abs(), sav->pos_abs() );
            if( dist < mp_nearest_dist ) {
                mp_nearest_dist = dist;
                mp_nearest_player = sav;
            }
        }
        Character *mp_prev_player = get_player_character_override();
        if( mp_nearest_player != &get_avatar() ) {
            set_player_character_override( mp_nearest_player );
        }

        // Critters in impassable tiles get pushed away, unless it's not impassable for them
        if( !critter.is_dead() && ( m.impassable( critter_pos ) &&
                                    !m.get_impassable_field_at( critter_pos ).has_value() ) &&
            !critter.can_move_to( critter_pos ) ) {
            dbg( D_ERROR ) << "game:monmove: " << critter.name()
                           << " can't move to its location!  (" << critter_pos.x()
                           << ":" << critter_pos.y() << ":" << critter_pos.z() << "), "
                           << m.tername( critter_pos );
            add_msg_debug( debugmode::DF_MONSTER, "%s can't move to its location!  (%d,%d,%d), %s",
                           critter.name(),
                           critter_pos.x(), critter_pos.y(), critter_pos.z(), m.tername( critter_pos ) );
            bool okay = false;
            for( const tripoint_bub_ms &dest : m.points_in_radius( critter_pos, 3 ) ) {
                if( critter.can_move_to( dest ) && g->is_empty( dest ) ) {
                    critter.setpos( m, dest );
                    okay = true;
                    break;
                }
            }
            if( !okay ) {
                // die of "natural" cause (overpopulation is natural)
                critter.die( &m, nullptr );
            }
        }

        if( !critter.is_dead() ) {
            critter.process_turn();
        }

        m.creature_in_field( critter );
        if( calendar::once_every( 1_days ) ) {
            if( critter.has_flag( mon_flag_MILKABLE ) ) {
                critter.refill_udders();
            }
            critter.try_biosignature();
            critter.try_reproduce();
        }
        while( critter.get_moves() > 0 && !critter.is_dead() && !critter.has_effect( effect_ridden ) ) {
            critter.made_footstep = false;
            // Controlled critters don't make their own plans
            if( !critter.has_effect( effect_controlled ) ) {
                // Formulate a path to follow
                critter.plan();
            } else {
                critter.set_moves( 0 );
                break;
            }
            critter.move(); // Move one square, possibly hit u
            critter.process_triggers();
            m.creature_in_field( critter );
        }

        if( !critter.is_dead() && !critter.is_hallucination() &&
            rl_dist( u.pos_abs(), critter.pos_abs() ) < u.enchantment_cache->modify_value(
                enchant_vals::mod::MOTION_ALARM, 0 ) ) {
            if( u.has_active_bionic( bio_alarm ) ) {
                u.mod_power_level( -bio_alarm->power_trigger );
                add_msg( m_warning, _( "Your motion alarm goes off!" ) );
                g->cancel_activity_or_ignore_query( distraction_type::motion_alarm,
                                                    _( "Your motion alarm goes off!" ) );
            } else {
                add_msg( m_warning, _( "You suddenly feel alerted!" ) );
                g->cancel_activity_or_ignore_query( distraction_type::motion_alarm,
                                                    _( "Your instincts warn you for danger!" ) );
            }
            if( u.has_effect( effect_sleep ) ) {
                u.wake_up();
            }
        }
        set_player_character_override( mp_prev_player );
    }

    g->cleanup_dead();

    // The remaining monsters are all alive, but may be outside of the reality bubble.
    // If so, despawn them. This is not the same as dying, they will be stored for later and the
    // monster::die function is not called.
    g->despawn_nonlocal_monsters();

    // Now, do active NPCs.
    for( npc &guy : g->all_npcs() ) {
        // DDA MP v4.0: netplay avatars are frozen while their players are
        // away (the a2 step drives them directly from the client); no AI may
        // move them, and their sleep effect stays as it is.
        if( guy.get_unique_id().rfind( "netplay_avatar:", 0 ) == 0 ) {
            m.creature_in_field( guy );
            // DDA MP v4.0a-345: per-turn Character state and the one-turn move
            // refill are handled by host_round_done() under the session's
            // region/anchor, including avatars that are inside this bubble.
            // Running them here as well would double-tick needs and effects.
            continue;
        }
        process_npc_turn( m, guy );
    }
    g->cleanup_dead();
}

/* DDA MP v4.0a-362: deterministic objects for the split double-tick test.
 * They sit next to the host, well inside the overlap between the host bubble
 * and a region teleported 40 tiles east. Active field/item/vehicle trace lines
 * must appear once per world turn, not once per map instance. */
static void mp_test_split_trace_fixture()
{
    if( std::getenv( "DDA_MP_TEST_SPLIT_TRACE" ) == nullptr ) {
        return;
    }
    static bool placed = false;
    if( placed ) {
        return;
    }
    placed = true;
    map &host = g->mp_host_map();
    const tripoint_bub_ms p = get_avatar().pos_bub();
    const tripoint_bub_ms field_pos = p + tripoint_rel_ms( 0, 2, 0 );
    const tripoint_bub_ms item_pos = p + tripoint_rel_ms( 2, 0, 0 );
    const tripoint_bub_ms veh_pos = p + tripoint_rel_ms( 4, 0, 0 );
    int field_ok = 0;
    int item_ok = 0;
    int veh_ok = 0;
    if( host.inbounds( field_pos ) ) {
        field_ok = host.add_field( field_pos, field_type_id( "fd_smoke" ), 1,
                                   1_hours ) ? 1 : 0;
    }
    if( host.inbounds( item_pos ) && host.i_at( item_pos ).empty() ) {
        host.add_item_or_charges( item_pos, item( itype_id( "candle_lit" ) ), false );
        item_ok = 1;
    }
    if( host.inbounds( veh_pos ) && !host.veh_at( veh_pos ) ) {
        vehicle *veh = host.add_vehicle( vproto_id( "bicycle" ), veh_pos, 0_degrees, 0,
                                         veh_spawn_status::PRISTINE, false, true );
        veh_ok = veh != nullptr ? 1 : 0;
    }
    if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
        const tripoint_abs_ms fp = host.get_abs( field_pos );
        const tripoint_abs_ms ip = host.get_abs( item_pos );
        const tripoint_abs_ms vp = host.get_abs( veh_pos );
        std::fprintf( f,
                      "test split fixture field=%d,%d,%d item=%d,%d,%d veh=%d,%d,%d "
                      "ok=%d%d%d\n",
                      fp.x(), fp.y(), fp.z(), ip.x(), ip.y(), ip.z(),
                      vp.x(), vp.y(), vp.z(), field_ok, item_ok, veh_ok );
        std::fclose( f );
    }
}

/* DDA MP v4.0a-143 (bubble split, step 4): the world turn the host just ran
 * for its own bubble, repeated for one split region. Called with the region's
 * map/viewer/creature tracker active, so every map-bound pass below describes
 * that player's surroundings. The calendar, weather and overmap are global and
 * stay once per turn; only the local simulation is repeated. */
void tick_split_region( Character &viewer )
{
    map &m = get_map();
    const int levz = m.get_abs_sub().z();
    // DDA MP v4.0a-357: map_cache, field pushes and vehicle follow/autopilot
    // use get_player_character(); make the region's avatar the player for the
    // whole tick instead of silently falling back to the host.
    Character *prev_player = get_player_character_override();
    set_player_character_override( &viewer );
    // DDA MP v4.0a-359: the host bubble and a split region overlap on the
    // MAPBUFFER. The host tick owns every submap inside its own map bounds;
    // the region only ticks the submaps outside them, so fields/items and
    // vehicles are not simulated twice per turn.
    map &host_map = g->mp_host_map();
    const bool split_tick = &m != &host_map;
    const int tick_region = netplay::host_active_region();
    if( split_tick ) {
        m.set_submap_tick_filter( [tick_region]( const tripoint_abs_sm & p ) {
            return netplay::host_submap_owned_by_region( tick_region, p );
        } );
        if( std::getenv( "DDA_MP_TEST_SPLIT_TRACE" ) != nullptr ) {
            const tripoint_abs_sm origin = m.get_abs_sub();
            const int size = m.getmapsize();
            int overlap = 0;
            int outside = 0;
            int tick_overlap = 0;
            int owned = 0;
            for( int x = 0; x < size; ++x ) {
                for( int y = 0; y < size; ++y ) {
                    const tripoint_abs_sm a( origin.x() + x, origin.y() + y, origin.z() );
                    if( m.should_tick_submap( a ) ) {
                        ++owned;
                    }
                    if( host_map.contains_abs_submap_xy( a ) ) {
                        ++overlap;
                        if( m.should_tick_submap( a ) ) {
                            ++tick_overlap;
                        }
                    } else {
                        ++outside;
                    }
                }
            }
            if( std::FILE *f = netplay::mp_diag_open( "netplay_actions.log" ) ) {
                std::fprintf( f,
                              "test split tick trace turn=%d region=%d abs=%d,%d,%d "
                              "overlap=%d outside=%d owned=%d tick_overlap=%d\n",
                              to_turn<int>( calendar::turn ), tick_region,
                              origin.x(), origin.y(), origin.z(), overlap, outside,
                              owned, tick_overlap );
                std::fclose( f );
            }
        }
    }
    mp_test_split_trace_fixture();
    m.build_floor_caches();
    m.process_falling();
    m.vehmove();
    m.process_fields();
    m.process_items();
    m.creature_in_field( viewer );
    m.build_map_cache_for( levz, true, viewer );
    monmove();
    m.furniture_terrain_emit_fields();
    if( split_tick ) {
        m.set_submap_tick_filter( nullptr );
    }
    set_player_character_override( prev_player );
}

void overmap_npc_move()
{
    avatar &u = get_avatar();
    std::vector<npc *> travelling_npcs;
    static constexpr int move_search_radius = 600;
    for( auto &elem : overmap_buffer.get_npcs_near_player( move_search_radius ) ) {
        if( !elem ) {
            continue;
        }
        npc *npc_to_add = elem.get();
        if( ( !npc_to_add->is_active() || rl_dist( u.pos_bub(), npc_to_add->pos_bub() ) > SEEX * 2 ) &&
            npc_to_add->mission == NPC_MISSION_TRAVELLING ) {
            travelling_npcs.push_back( npc_to_add );
        }
    }
    bool npcs_need_reload = false;
    for( npc *&elem : travelling_npcs ) {
        if( elem->has_omt_destination() ) {
            if( !elem->omt_path.empty() ) {
                if( rl_dist( elem->omt_path.back(), elem->pos_abs_omt() ) > 2 ) {
                    // recalculate path, we got distracted doing something else probably
                    elem->omt_path.clear();
                } else if( elem->omt_path.back() == elem->pos_abs_omt() ) {
                    elem->omt_path.pop_back();
                }
            }
            if( elem->omt_path.empty() ) {
                elem->omt_path = overmap_buffer.get_travel_path( elem->pos_abs_omt(), elem->goal,
                                 overmap_path_params::for_npc() ).points;
                if( elem->omt_path.empty() ) { // goal is unreachable, or already reached goal, reset it
                    elem->goal = npc::no_goal_point;
                }
            } else {
                elem->travel_overmap( elem->omt_path.back() );
                npcs_need_reload = true;
            }
        }
        if( !elem->has_omt_destination() && calendar::once_every( 1_hours ) && one_in( 3 ) ) {
            // travelling destination is reached/not set, try different one
            elem->set_omt_destination();
        }
    }
    if( npcs_need_reload ) {
        g->reload_npcs();
    }
}

} // namespace

void game::handle_progress_ui()
{
    avatar &u = get_avatar();

    // handle activity/progress/waiting UI
    const bool player_is_sleeping = u.has_effect( effect_sleep );
    bool wait_redraw = false;
    std::string wait_message;
    time_duration wait_refresh_rate;
    if( player_is_sleeping ) {
        wait_redraw = true;
        wait_message = _( "Wait till you wake upвЂ¦" );
        wait_refresh_rate = 30_minutes;
    } else if( const std::optional<std::string> progress = u.activity.get_progress_message( u ) ) {
        wait_redraw = true;
        wait_message = *progress;
        if( u.activity.is_interruptible() && u.activity.interruptable_with_kb ) {
            wait_message += string_format( _( "\n%s to interrupt" ), press_x( ACTION_PAUSE ) );
        }
        if( u.activity.id() == ACT_AUTODRIVE ) {
            wait_refresh_rate = 1_turns;
        } else if( u.activity.id() == ACT_FIRSTAID ) {
            wait_refresh_rate = 5_turns;
        } else {
            wait_refresh_rate = 5_minutes;
        }
    }
    if( wait_redraw ) {
        if( first_redraw_since_waiting_started ||
            calendar::once_every( std::min( 1_minutes, wait_refresh_rate ) ) ) {
            if( first_redraw_since_waiting_started || calendar::once_every( wait_refresh_rate ) ) {
                ui_manager::redraw();
            }

            // Avoid redrawing the main UI every time due to invalidation
#ifdef TILES
            // If an ImGui window just closed and cleared the buffer, do a full
            // redraw now before blocking UIs below.
            if( cataimgui::clear_pending() ) {
                ui_manager::redraw();
            }
#endif
            ui_adaptor dummy( ui_adaptor::disable_uis_below {} );
            if( !wait_popup ) {
                wait_popup = std::make_unique<static_popup>();
            }
            wait_popup->on_top( true ).wait_message( "%s", wait_message );
            ui_manager::redraw();
            refresh_display();
            first_redraw_since_waiting_started = false;
        }
    } else {
        // Nothing to wait for now
        wait_popup_reset();
        first_redraw_since_waiting_started = true;
    }
}

void game::mp_tick_split_regions()
{
    netplay::host_tick_split_regions( []( Character & viewer ) {
        tick_split_region( viewer );
    } );
}

bool game::do_turn()
{
    if( is_game_over() ) {
        return turn_handler::cleanup_at_end();
    }

    drain_renderer_recovery();

    weather_manager &weather = get_weather();

    // Increment game turn
    if( new_game ) {
        new_game = false;
        weather.on_game_start();
    } else {
        gamemode->per_turn();
        calendar::turn += 1_turns;
    }
    //used for dimension swapping
    if( swapping_dimensions ) {
        swapping_dimensions = false;
    }
    play_music( music::get_music_id_string() );

    // starting a new turn, clear out temperature cache
    weather.temperature_cache.clear();

    if( npcs_dirty ) {
        load_npcs();
    }

    timed_event_manager &timed_events = get_timed_events();
    timed_events.process();
    get_item_wakeups().process( calendar::turn );
    if( calendar::once_every( 1_hours ) ) {
        get_craft_reservations().sweep_expired_records();
    }
    mission::process_all();
    avatar &u = get_avatar();
    map &m = get_map();
    // If controlling a vehicle that is owned by someone else
    if( u.in_vehicle && u.controlling_vehicle ) {
        vehicle *veh = veh_pointer_or_null( m.veh_at( u.pos_bub() ) );
        if( veh && !veh->handle_potential_theft( u, true ) ) {
            veh->handle_potential_theft( u, false, false );
        }
    }

    // If you're inside a wall or something and haven't been telefragged, let's get you out.
    if( ( m.impassable( u.pos_bub() ) && !m.impassable_field_at( u.pos_bub() ) ) &&
        !m.has_flag( ter_furn_flag::TFLAG_CLIMBABLE, u.pos_bub() ) ) {
        u.stagger();
    }

    // If riding a horse - chance to spook
    if( u.is_mounted() ) {
        u.check_mount_is_spooked();
    }
    if( calendar::once_every( 1_days ) ) {
        overmap_buffer.process_mongroups();
    }

    // Move hordes every turn, move_hordes has its own rate limiting
    overmap_buffer.move_hordes();
    if( calendar::once_every( time_duration::from_minutes( 2.5 ) ) ) {
        if( u.has_trait( trait_HAS_NEMESIS ) ) {
            overmap_buffer.move_nemesis();
        }
    }

    debug_hour_timer.print_time();

    u.update_body();

    // Auto-save if autosave is enabled
    if( get_option<bool>( "AUTOSAVE" ) &&
        calendar::once_every( 1_turns * get_option<int>( "AUTOSAVE_TURNS" ) ) &&
        !u.is_dead_state() ) {
        autosave();
    }

    weather.update_weather();

    reset_light_level();
    m.mark_turn_light_dirty();

    perhaps_add_random_npc( /* ignore_spawn_timers_and_rates = */ false );

    // process avatar activities (ignoring user input)
    u.process_activity();

    // Process NPC sound events before they move or they hear themselves talking
    for( npc &guy : all_npcs() ) {
        if( rl_dist( guy.pos_bub(), u.pos_bub() ) < MAX_VIEW_DISTANCE ) {
            sounds::process_sound_markers( &guy );
        }
    }

    music::deactivate_music_id( music::music_id::sound );

    // Process sound events into sound markers for display to the player.
    sounds::process_sound_markers( &u );

    if( u.is_deaf() ) {
        sfx::do_hearing_loss();
    }

    // DDA MP v4.0a-163/175: a host in long wait auto-passes its own turn, but
    // ONLY when the player pressed nothing. The input pass below still runs
    // (with the short host poll) so ESC and every other key keep working.
    const bool mp_lw_autopass = netplay::host_is_running() &&
                                netplay::host_session_count() > 0 &&
                                netplay::host_any_active_client() &&
                                netplay::long_wait_active() && !u.has_effect( effect_sleep );

    // avatar processes human input through handle_action()
    if( !u.has_effect( effect_sleep ) || uquit == QUIT_WATCH ) {
        if( u.get_moves() > 0 || uquit == QUIT_WATCH ) {
            while( u.get_moves() > 0 || uquit == QUIT_WATCH ) {
                // handle_action() may cause map updates, creatures to die
                m.process_falling();
                cleanup_dead();

                mon_info_update();
                // Process any new sounds the player caused during their turn.
                for( npc &guy : all_npcs() ) {
                    if( rl_dist( guy.pos_bub(), u.pos_bub() ) < MAX_VIEW_DISTANCE ) {
                        sounds::process_sound_markers( &guy );
                    }
                }
                explosion_handler::process_explosions();
                sounds::process_sound_markers( &u );
                if( !u.activity && uquit != QUIT_WATCH
                    && ( !u.has_distant_destination() || calendar::once_every( 10_seconds ) ) ) {
                    wait_popup_reset();
                    ui_manager::redraw();
                }

                if( queue_screenshot ) {
                    take_screenshot();
                    queue_screenshot = false;
                }

                const bool mp_acted = handle_action();
                if( mp_acted ) {
                    ++moves_since_last_save;
                    u.action_taken();
                    netplay::host_mark_input_done();
                } else if( mp_lw_autopass ) {
                    // DDA MP v4.0a-175: nothing was pressed - pass the turn.
                    u.set_moves( 0 );
                    if( netplay::mp_diag_enabled() ) {
                        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                            std::fprintf( f, "lw: autopass (no key)\n" );
                            std::fclose( f );
                        }
                    }
                    break;
                }

                if( is_game_over() ) {
                    return turn_handler::cleanup_at_end();
                }

                if( uquit == QUIT_WATCH ) {
                    break;
                }

                // avatar processes moves for activities started by handle_action()
                u.process_activity();
            }
            // Reset displayed sound markers now that the turn is over.
            // We only want this to happen if the player had a chance to examine the sounds.
            sounds::reset_markers();
        } else {
            // Rate limit key polling to 10 times a second.
            static auto start = std::chrono::time_point_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() );
            const auto now = std::chrono::time_point_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() );
            if( ( now - start ).count() > 100 ) {
                if( handle_key_blocking_activity() ) {
                    netplay::host_mark_input_done();
                }
                start = now;
            }

            mon_info_update();

            // If player is performing a task, a monster is dangerously close,
            // and monster can reach to the player or it has some sort of a ranged attack,
            // warn them regardless of previous safemode warnings
            if( u.activity ) {
                for( std::pair<const distraction_type, std::string> &dist : u.activity.get_distractions() ) {
                    if( cancel_activity_or_ignore_query( dist.first, dist.second ) ) {
                        break;
                    }
                }
            }
        }
    }

    // DDA MP v4.0a-155: all players input first, then the world advances.
    // The host input pass above is never withheld; only the world turn waits
    // for the remaining sessions to spend their action pool. Long waits, long
    // activities, sleep and dead avatars are already excluded by
    // host_round_done().
    if( netplay::host_is_running() && netplay::host_session_count() > 0 &&
        !netplay::host_round_done() ) {
        // DDA MP v4.0a-158: wait inside this call instead of returning to the
        // main loop. Returning re-entered do_turn, which incremented the
        // calendar and re-ran the pre-input pass on every iteration, so time
        // raced while one side was still entering its orders.
        static catacurses::window mp_wait_win;
        const int mp_wait_w = std::min( TERMX, 48 );
        if( !mp_wait_win ) {
            mp_wait_win = catacurses::newwin( 1, mp_wait_w,
                                              point( std::max( 0, ( TERMX - mp_wait_w ) / 2 ), 0 ) );
        }
        static auto mp_host_key_poll = std::chrono::steady_clock::now();
        static auto mp_wait_hold_log = std::chrono::steady_clock::now();
        // Test forensics: the calendar must not move while this loop waits.
        if( netplay::mp_diag_enabled() ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "round wait begin turn=%d\n",
                              to_turn<int>( calendar::turn ) );
                std::fclose( f );
            }
        }
        while( !netplay::host_round_done() ) {
            netplay::host_pump_snapshot_requests();
            netplay::host_pump_avatar_ops();
            netplay::host_pump_avatar_keys();
            netplay::host_pump_inventory_actions();
            netplay::host_pump_client_actions();
            netplay::host_pump_intents();
            if( netplay::mp_diag_enabled() ) {
                static auto mp_rw_last = std::chrono::steady_clock::now();
                const auto mp_rw_now = std::chrono::steady_clock::now();
                if( mp_rw_now - mp_rw_last > std::chrono::seconds( 5 ) ) {
                    mp_rw_last = mp_rw_now;
                    if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                        std::fprintf( f, "roundwait alive sessions=%d\n",
                                      static_cast<int>( netplay::host_session_count() ) );
                        std::fclose( f );
                    }
                }
            }
            inp_mngr.pump_events();
            static auto mp_last_wait_snap = std::chrono::steady_clock::now();
            const auto mp_wait_now = std::chrono::steady_clock::now();
            if( mp_wait_now - mp_last_wait_snap > std::chrono::milliseconds( 250 ) ) {
                mp_last_wait_snap = mp_wait_now;
                netplay::host_game_tick();
            }
            if( netplay::mp_diag_enabled() &&
                mp_wait_now - mp_wait_hold_log > std::chrono::seconds( 2 ) ) {
                mp_wait_hold_log = mp_wait_now;
                if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                    std::fprintf( f, "round wait hold turn=%d\n",
                                  to_turn<int>( calendar::turn ) );
                    std::fclose( f );
                }
            }
            // A host with no action points still has to give input for this
            // round; poll its keyboard here, since the normal input pass ran.
            const auto mp_wait_key_now = std::chrono::steady_clock::now();
            if( mp_wait_key_now - mp_host_key_poll > std::chrono::milliseconds( 100 ) ) {
                mp_host_key_poll = mp_wait_key_now;
                // DDA MP v4.0a-175: in long wait the host auto-passes, but its
                // keyboard must keep working - ESC opens the main menu so the
                // mode can be switched off again.
                if( netplay::long_wait_active() || !netplay::host_input_done() ) {
                    static auto mp_lw_poll_log = std::chrono::steady_clock::now() -
                                                 std::chrono::seconds( 10 );
                    const auto mp_lw_now = std::chrono::steady_clock::now();
                    if( netplay::mp_diag_enabled() &&
                        mp_lw_now - mp_lw_poll_log > std::chrono::seconds( 1 ) ) {
                        mp_lw_poll_log = mp_lw_now;
                        if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                            std::fprintf( f, "lw poll\n" );
                            std::fclose( f );
                        }
                    }
                    // DDA MP v4.0a-227: poll only the main-menu action here.
                    // handle_action() can return the input timeout action (which
                    // pauses the turn), and while the round gate waits it did not
                    // reliably open the menu, so the host could not switch long
                    // wait off with ESC.
                    static input_context mp_lw_ctxt = get_default_mode_input_context();
                    mp_lw_ctxt.set_timeout( 0 );
                    bool mp_open_menu = mp_lw_ctxt.handle_input() == "main_menu";
#if defined(TILES)
                    // The input manager may consume ESC before the local
                    // context sees it. Poll the physical key as a fallback.
                    static bool mp_esc_was_down = false;
                    const bool mp_esc_down = IsScancodePressed( SDL_SCANCODE_ESCAPE );
                    if( mp_esc_down && !mp_esc_was_down ) {
                        mp_open_menu = true;
                    }
                    mp_esc_was_down = mp_esc_down;
#endif
                    if( mp_open_menu ) {
                        if( netplay::mp_diag_enabled() ) {
                            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                                std::fprintf( f, "lw menu\n" );
                                std::fclose( f );
                            }
                        }
                        handle_main_menu();
                    } else if( !netplay::long_wait_active() &&
                               !netplay::host_input_done() &&
                               handle_key_blocking_activity() ) {
                        netplay::host_mark_input_done();
                    }
                }
            }
            if( is_game_over() ) {
                return turn_handler::cleanup_at_end();
            }
            invalidate_main_ui_adaptor();
            ui_manager::redraw();
            // Show the waiting hint while the clients spend their remaining
            // action points.
            if( !netplay::long_wait_active() ) {
            werase( mp_wait_win );
            mvwprintz( mp_wait_win, point( 0, 0 ), c_yellow, netplay::fork_text( "Waiting for other players..." ) );
            wnoutrefresh( mp_wait_win );
            }
            netplay::host_draw_long_wait_hint( 1 );
            refresh_display();
            std::this_thread::sleep_for( std::chrono::milliseconds( 16 ) );
        }
        if( netplay::mp_diag_enabled() ) {
            if( std::FILE *f = netplay::mp_diag_open( "netplay_tiles.log" ) ) {
                std::fprintf( f, "round wait end turn=%d\n",
                              to_turn<int>( calendar::turn ) );
                std::fclose( f );
            }
        }
    }

    if( driving_view_offset.x() != 0 || driving_view_offset.y() != 0 ) {
        // Still have a view offset, but might not be driving anymore,
        // or the option has been deactivated,
        // might also happen when someone dives from a moving car.
        // or when using the handbrake.
        vehicle *veh = veh_pointer_or_null( m.veh_at( u.pos_bub() ) );
        calc_driving_offset( veh );
    }

    scent_map &scent = get_scent();
    // No-scent debug mutation has to be processed here or else it takes time to start working
    if( !u.has_flag( json_flag_NO_SCENT ) ) {
        scent.set( u.pos_bub(), u.scent, u.get_type_of_scent() );
        overmap_buffer.set_scent( u.pos_abs_omt(),  u.scent );
    }
    scent.update( u.pos_bub(), m );

    // We need floor cache before checking falling 'n stuff
    m.build_floor_caches();

    m.process_falling();
    m.vehmove();
    m.process_fields();
    m.process_items();
    explosion_handler::process_explosions();
    m.creature_in_field( u );

    // Apply sounds from previous turn to monster and NPC AI.
    sounds::process_sounds();
    const int levz = m.get_abs_sub().z();
    // Update vision caches for monsters. If this turns out to be expensive,
    // consider a stripped down cache just for monsters.
    m.build_map_cache( levz, true );

    // process monster and npc turn
    monmove();

    if( calendar::once_every( time_between_npc_OM_moves ) ) {
        overmap_npc_move();
    }
    m.furniture_terrain_emit_fields();
    // required after monsters move and fields emit
    mon_info_update();

    // DDA MP v4.0a-143: every other region ticks in the same world turn, one
    // after another. The host context is restored before the code below.
    mp_tick_split_regions();

    // replenish avatar moves
    u.process_turn();

    if( u.get_moves() < 0 && get_option<bool>( "FORCE_REDRAW" ) ) {
        ui_manager::redraw();
        refresh_display();
    }

    if( levz >= 0 && !u.is_underwater() ) {
        handle_weather_effects( weather.weather_id );
    }

    handle_progress_ui();

    u.update_bodytemp();
    u.update_body_wetness( *weather.weather_precise );
    u.apply_wetness_morale( weather.temperature );

    if( calendar::once_every( 1_minutes ) ) {
        u.update_morale();
        for( npc &guy : all_npcs() ) {
            guy.update_morale();
            guy.check_and_recover_morale();
        }
    }

    if( calendar::once_every( 9_turns ) ) {
        u.check_and_recover_morale();
    }

    if( calendar::once_every( 1_days ) ) {
        u.mod_trauma( -1 );
        for( npc &guy : all_npcs() ) {
            guy.mod_trauma( -1 );
        }
    }

    if( !u.is_deaf() ) {
        sfx::remove_hearing_loss();
    }
    sfx::do_danger_music();
    sfx::do_vehicle_engine_sfx();
    sfx::do_vehicle_exterior_engine_sfx();
    sfx::do_low_stamina_sfx();

    // reset player noise
    u.volume = 0;

    // Calculate bionic power balance
    u.power_balance = u.get_power_level() - u.power_prev_turn;
    u.power_prev_turn = u.get_power_level();

#if defined(EMSCRIPTEN)
    // This will cause a prompt to be shown if the window is closed, until the
    // game is saved.
    EM_ASM( window.game_unsaved = true; );
#endif

    debug_menu::debug_capture::tick_if_active();
    // DDA MP: stream the current view to connected network sessions once per
    // world turn (and collect any queued remote keystrokes for the next turn).
    netplay::host_game_tick();
    // DDA MP v4.0a-7: a fresh turn round вЂ” clients may give their orders again.
    netplay::host_note_world_turn();
    return false;
}
