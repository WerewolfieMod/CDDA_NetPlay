// CataDDA Multiplayer ("DDA MP") — user-facing flows:
//  * in-game "Open world to network" host dialog,
//  * in-game/main-menu "Join by IP…" client flow,
//  * the remote-session fullscreen ASCII viewer (`run_view_loop`).

#include "netplay.h"
#include "inventory_source.h"

#include <array>
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include "cursesdef.h"
#include "cursesport.h"
#include "avatar.h"      // get_avatar (native character creation)
#include "bionics.h"     // read-only bionic list on the client mirror
#include "mutation.h"    // read-only mutation list on the client mirror
#include "character_martial_arts.h" // style picker on the client mirror
#include "crafting_gui.h" // select_crafter_and_crafting_recipe (client craft)
#include "recipe.h"       // recipe::ident (craft intent)
#include "recipe_dictionary.h" // recipe_dict / recipe_subset (view recipe)
#include "skill.h"        // SkillLevel (client mirror parity logs)
#include "faction.h"
#include "clzones.h"
#include "field.h"       // fields mirrored into the native map
#include "field_type.h"  // field_type_str_id
#include "creature.h"    // Creature::attitude_raw_string (attitude badge)
#include "debug.h"       // debug_suppress_prompts (fat client load)
#include "display.h"
#include "init.h"        // DynamicDataLoader (fat client finalize guard)
#include "json.h"        // JsonOut (avatar profile serialization)
#include "json_loader.h" // profile/json cfg parsing
#include "cata_utility.h" // write_to_file / read_from_file_optional (client prefs)
#include "path_info.h"   // PATH_INFO::config_dir (client prefs)
#include "sdl_wrappers.h" // GetTicks (view probe timestamps)
#include "sdltiles.h"     // display_buffer_draw_scope (single-pass client frame)
#include "game.h"        // g (fat client world data load)
#include "profession.h"  // client-local profession fallback
#include "scenario.h"    // get_scenario/set_scenario
#include "line.h"        // line_to (aim trajectory)
#include "version.h"     // VERSION for the data manifest
#include "weather.h"      // host clock/weather for native lighting
#include "map.h"         // get_map (client-side pickup selector scratch tile)
#include "mapbuffer.h"   // synthetic client-side map bubble
#include "messages.h"    // client journal mirrored into the game's message list
#include "move_mode.h"   // stock movement-mode picker (client mirror)
#include "scores_ui.h"   // single-player death scores screen on the client
#include "construction.h"        // client-side construction list (data only)
#include "construction_group.h"  // construction group names
#include "diary.h"        // session-local diary for remote characters
#include "effect.h"      // effect ids/names for the client's effect-change lines
#include "overmapbuffer.h" // weather/overmap context for map::load
#include "overmap_ui.h"    // client-side sky/time window

#include "submap.h"      // synthetic client-side map bubble
#include "vehicle.h"     // mirrored host vehicle for native veh_interact
#include "smart_controller_ui.h" // client-side smart controller settings
#include "lightmap.h"    // lit_level (client light overlay)
#include "mtype.h"
#include "input_context.h"
#include "input.h"
#include "inventory_ui.h"
#include "inventory.h"
#include "item_category.h"
#include "itype.h"
#include "mission.h"
#include "veh_type.h"
#include "game_inventory.h"
#include "flag.h"
#include "ranged.h"
#include "npc.h"
#include "trade_ui.h"
#include "monster.h"
#include "creature_tracker.h"
#include "loading_ui.h"  // loading_ui::done (releases the splash adaptors)
#include "output.h"
#include "uilist.h"
#include "ui_manager.h"
#include "action.h"
#include "auto_note.h"
#include "auto_pickup.h"
#include "bodygraph.h"
#include "distraction_manager.h"
#include "help.h"
#include "options.h"
#include "panels.h"
#include "safemode_ui.h"
#include "ui_extended_description.h"
#include "cata_imgui.h"
#include "imgui/imgui.h"
#include "worldfactory.h" // world_generator / WORLD (fat client)
#include "mod_manager.h"  // check_mods_list (fat client world load)

#include "string_input_popup.h"
#include "catacharset.h"
#include "wcwidth.h"
#include "color.h"
#include "string_formatter.h"
#include "translations.h"

#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

namespace netplay
{

/// DDA MP v4.0a-186: full-screen map view built from the streamed overmap
/// minimap block. Opened from the client action menu, closed by any key.
static bool mp_map_open = false;
/// DDA MP v4.0a-210: diary is session-local; session characters have no avatar
/// diary object on the host.
static std::unique_ptr<diary> mp_session_diary;

/* DDA MP v4.0a-86: one-line long-wait notice, drawn by the host under the
 * "Waiting for other players..." line. No-op while the mode is off. */
void host_draw_long_wait_hint( int row )
{
    if( !long_wait_active() ) {
        return;
    }
    const int w = std::min( TERMX, 48 );
    static catacurses::window wins[2];
    static int win_w[2] = { -1, -1 };
    const int slot = row == 1 ? 1 : 0;
    catacurses::window &win = wins[slot];
    if( !win || win_w[slot] != w ) {
        win = catacurses::newwin( 1, w, point( std::max( 0, ( TERMX - w ) / 2 ), slot ) );
        win_w[slot] = w;
        if( !win ) {
            return;
        }
    }
    werase( win );
    mvwprintz( win, point( 0, 0 ), c_light_green, _( "Long wait mode is on" ) );
    wnoutrefresh( win );
}

/* DDA MP v4.0a-180: progress line for the host while it helps a client. Draws
 * on the requested top row; when the hint becomes empty the row is erased once
 * and further calls are no-ops. */
void host_draw_help_hint( int row )
{
    const std::string &hint = host_help_hint();
    const int w = std::min( TERMX, 64 );
    static catacurses::window wins[2];
    static int win_w[2] = { -1, -1 };
    static bool cleared[2] = { true, true };
    const int slot = row == 1 ? 1 : 0;
    if( hint.empty() && cleared[slot] ) {
        return;
    }
    catacurses::window &win = wins[slot];
    if( !win || win_w[slot] != w ) {
        win = catacurses::newwin( 1, w, point( std::max( 0, ( TERMX - w ) / 2 ), slot ) );
        win_w[slot] = w;
        if( !win ) {
            return;
        }
    }
    werase( win );
    if( hint.empty() ) {
        cleared[slot] = true;
    } else {
        mvwprintz( win, point( 0, 0 ), c_light_blue, hint );
        cleared[slot] = false;
    }
    wnoutrefresh( win );
}

/* ------------------------------------------------------------------ */
/* chunk helpers                                                       */
/* ------------------------------------------------------------------ */

/// DDA MP v4.0a-129: true once the character JSON has been applied to g->u.
static bool mp_native_avatar_ready = false;

std::string describe_endpoint()
{
    if( host_is_running() ) {
        return string_format( netplay::fork_text( "[%d] Listening on %d" ), host_session_count(), host_listen_port() );
    }
    return netplay::fork_text( "[x] Not listening" );
}

/* ------------------------------------------------------------------ */
/* in-game host dialog ("Open world to network")                       */
/* ------------------------------------------------------------------ */

void show_host_dialog()
{
    input_context ctxt( "NETPLAY_HOST", keyboard_mode::keycode );
    ctxt.register_action( "CONFIRM" );
    ctxt.register_action( "QUIT" );
    ctxt.register_action( "HELP_KEYBINDINGS" );

    // DDA MP v4.0a-99: keep serving connected clients while this dialog stays
    // open. It used to block on input, so a host that left the dialog up never
    // answered a join (avatar ops/snapshots queued until ESC). 100 ms keeps the
    // join latency low without repainting this menu 30 times a second.
    ctxt.set_timeout( 100 );

    while( true ) {
        if( host_is_running() ) {
            host_pump_snapshot_requests();
            host_pump_avatar_ops();
            host_pump_avatar_keys();
            host_pump_inventory_actions();
            host_pump_client_actions();
            host_pump_intents();
        }
        ui_manager::redraw();

        const int height = 12;
        const int width  = 60;
        const int x_start = std::max( 0, ( TERMX - width ) / 2 );
        const int y_start = std::max( 0, ( TERMY - height ) / 2 );

        catacurses::window win =
            catacurses::newwin( height, width, point( x_start, y_start ) );

        werase( win );
        draw_border( win, c_white, _( "Open world to network" ) );
        mvwprintw( win, point( 2, 2 ), string_format( netplay::fork_text( "Protocol: DDA MP 0.1  Port: %d" ), DEFAULT_PORT ) );
        mvwprintw( win, point( 2, 3 ), describe_endpoint() );
        if( !host_is_running() ) {
            mvwprintw( win, point( 2, 4 ),
                       netplay::fork_text( "<ENTER>: start listener on port 24224" ) );
        } else {
            mvwprintw( win, point( 2, 4 ),
                       netplay::fork_text( "<ENTER>: stop listener" ) );
            const std::vector<std::string> names = host_session_names();
            int line = 5;
            if( names.empty() ) {
                mvwprintw( win, point( 2, line ), _( "No players connected yet." ) );
                line++;
            } else {
                mvwprintw( win, point( 2, line ), string_format( netplay::fork_text( "Players (%d):" ), static_cast<int>( names.size() ) ) );
                line++;
                for( const std::string &n : names ) {
                    if( line > height - 4 ) {
                        break;
                    }
                    mvwprintw( win, point( 3, line ), "- " + n );
                    line++;
                }
            }
        }
        mvwprintw( win, point( 2, height - 3 ), _( "<ESC>: close and return" ) );

        wnoutrefresh( win );

        const std::string action = ctxt.handle_input();
        if( action == "QUIT" ) {
            break;
        } else if( action == "CONFIRM" ) {
            if( !host_is_running() ) {
                // DDA MP v4.0a-226: diagnostics used to be on for every build.
                // They now cost disk I/O, so the host chooses per session.
                uilist diag_menu;
                diag_menu.text = netplay::fork_text( "Netplay diagnostics for this host session" );
                diag_menu.addentry( 0, true, 'n',
                                    netplay::fork_text( "Start without diagnostics (recommended)" ) );
                diag_menu.addentry( 1, true, 'd',
                                    netplay::fork_text( "Start with debug logging" ) );
                diag_menu.query();
                if( diag_menu.ret < 0 ) {
                    continue;
                }
                netplay::set_diag_enabled( diag_menu.ret == 1 );
                if( netplay::host_start( netplay::DEFAULT_PORT ) ) {
                } else {
                    popup( string_format( netplay::fork_text( "Failed to bind the listener. Port %d may be in use." ), DEFAULT_PORT ) );
                }
            } else {
                netplay::host_stop();
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* fat client: host world static data                                  */
/* ------------------------------------------------------------------ */

static std::string fat_client_loaded_world;

/* DDA MP v3.9: diagnostics master switch (fat-load notes, tiles frame
 * traces, view probes) - built-in (mp_diag_dir). Off by default; the host
 * menu can switch it on, DDA_MP_DIAG overrides. */
static bool mp_netplay_diag_on()
{
    return mp_diag_enabled();
}

// Appends to netplay_tiles.log (same channel as the replay renderer trace).
static void mp_fat_log( const std::string &msg )
{
    if( !mp_netplay_diag_on() ) {
        return;
    }
    try {
        std::ofstream f( netplay::mp_diag_dir() + "\\netplay_tiles.log", std::ios::app );
        if( f ) {
            f << msg << "\n";
        }
    } catch( ... ) { }
}

/// Look the host world up without worldfactory::get_world()'s
/// "Requested non-existing world, prepare for crash" debug message. A client
/// that never opened the world menu has an empty world list, and that modal
/// used to block the whole join flow (it waits for SPACE).
static WORLD *mp_find_local_world( const std::string &name )
{
    if( world_generator == nullptr || name.empty() ) {
        return nullptr;
    }
    const auto &all = world_generator->get_all_worlds();
    const auto it = all.find( name );
    return it == all.end() ? nullptr : it->second.get();
}

/// Load the host-announced world's mod data on the client (idempotent).
/// Call right after the connection is accepted, so world/mod loading starts
/// immediately instead of waiting for the first frame / user input.
static void fat_client_load_data()
{
    std::string wname = client_host_world_name();
    // The WELCOME frame races with client_connect returning: give the
    // reader thread a moment so the "join" click leads straight into
    // world data loading.
    for( int i = 0; wname.empty() && client_is_connected() && i < 40; i++ ) {
        std::this_thread::sleep_for( std::chrono::milliseconds( 50 ) );
        wname = client_host_world_name();
    }
    if( wname.empty() || wname == fat_client_loaded_world ) {
        return;
    }
    fat_client_loaded_world = wname;
    mp_fat_log( "tiles: fat client loading world '" + wname + "'" );
    try {
        if( DynamicDataLoader::get_instance().is_data_finalized() ) {
            // This process already played a local game: static data is
            // finalized and additive loading would assert. Keep the
            // ascii + snapshot drawing path.
            mp_fat_log( "tiles: fat client skipped, static data already finalized" );
        } else {
            WORLD *w = mp_find_local_world( wname );
            // DDA MP v4.0a-122: no local world? Build a virtual one from the
            // host's WELCOME mod list. Only the mod packs matter for loading
            // the game data; map/world state arrives in snapshots.
            static std::unique_ptr<WORLD> mp_virtual_world;
            if( w == nullptr ) {
                std::vector<std::string> host_mods = netplay::client_host_mods();
                if( const char *missing_test = std::getenv( "DDA_MP_TEST_MANIFEST_MISSING" );
                    missing_test != nullptr && missing_test[0] != '\0' ) {
                    host_mods.emplace_back( missing_test );
                }
                if( !host_mods.empty() ) {
                    std::map<std::string, std::string> available_mods;
                    for( const mod_id &m : world_generator->get_mod_manager().all_mods() ) {
                        available_mods[m.str()] = m->version;
                    }
                    std::string manifest_error;
                    for( const std::string &id : host_mods ) {
                        if( available_mods.find( id ) == available_mods.end() ) {
                            manifest_error += ( manifest_error.empty() ? "" : ", " ) + id;
                        }
                    }
                    if( !manifest_error.empty() ) {
                        const std::string msg = string_format(
                                                    "Missing mod data: %s. Install the same mods as the host.",
                                                    manifest_error.c_str() );
                        mp_fat_log( "tiles: " + msg );
                        netplay::client_set_join_error( msg );
                        netplay::client_disconnect();
                        return;
                    }
                    for( const auto &kv : netplay::client_host_mod_versions() ) {
                        const auto it = available_mods.find( kv.first );
                        if( it != available_mods.end() && !kv.second.empty() &&
                            it->second != kv.second ) {
                            const std::string msg = string_format(
                                                        "Mod version mismatch: %s host=%s local=%s.",
                                                        kv.first.c_str(), kv.second.c_str(),
                                                        it->second.c_str() );
                            mp_fat_log( "tiles: " + msg );
                            netplay::client_set_join_error( msg );
                            netplay::client_disconnect();
                            return;
                        }
                    }
                    mp_virtual_world = std::make_unique<WORLD>( wname );
                    mp_virtual_world->active_mod_order.clear();
                    for( const std::string &id : host_mods ) {
                        mp_virtual_world->active_mod_order.emplace_back( mod_id( id ) );
                    }
                    w = mp_virtual_world.get();
                    mp_fat_log( string_format( "tiles: virtual world from host mods (%d)",
                                               static_cast<int>( host_mods.size() ) ) );
                }
            }
            if( w != nullptr && g != nullptr ) {
                // DDA MP v4.0a-123: adopt the host's world options so the
                // client's season length, spawn rates and map rules match.
                for( const auto &kv : netplay::client_host_world_options() ) {
                    if( get_options().has_option( kv.first ) &&
                        get_options().get_option( kv.first ).getPage() == "world_default" ) {
                        w->WORLD_OPTIONS[kv.first].setValue( kv.second );
                    }
                }
                world_generator->set_active_world( w );
                debug_suppress_prompts( true );
                // Mirror game::setup(): core JSON first, then the world's mod
                // packs (loading only the packs leaves the core definitions -
                // traps, terrain, items - undefined and the first mapgen with
                // an unknown id aborts the whole load).
                if( !g->is_core_data_loaded() ) {
                    g->load_core_data();
                }
                world_generator->get_mod_manager().check_mods_list( w );
                g->load_world_modfiles();
                // DDA MP v4.0a-122: the map object was constructed before the
                // world's packs were registered, so its trap table is too
                // small; writing a trap terrain (e.g. t_gutter_downspout)
                // would index past traplocs. Rebuild the map after loading,
                // exactly like game::load does.
                get_map() = map();
                panel_manager::get_manager().init();
                debug_suppress_prompts( false );
                // Same as game_io's own world load flow: release the
                // loading screen afterwards, otherwise its splash/adaptors
                // repaint over our fullscreen replay on every ui redraw.
                loading_ui::done();
                mp_fat_log( "tiles: fat client world data ok" );
            } else {
                mp_fat_log( "tiles: fat client world '" + wname +
                            "' not found locally; basic fidelity only" );
            }
        }
    } catch( const std::exception &err ) {
        debug_suppress_prompts( false );
        mp_fat_log( std::string( "tiles: fat client load EXCEPTION " ) + err.what() );
    } catch( ... ) {
        debug_suppress_prompts( false );
        mp_fat_log( "tiles: fat client load EXCEPTION unknown" );
    }
    // DDA MP v4.0a-326: report the loaded data manifest once.
    static bool mp_manifest_reported = false;
    if( !mp_manifest_reported && netplay::client_is_connected() ) {
        mp_manifest_reported = true;
        const std::string local_hash = netplay::data_manifest_hash();
        const std::string host_hash = netplay::client_host_manifest_hash();
        mp_fat_log( string_format( "tiles: manifest host=%s local=%s game=%s/%s netplay=%s/%s",
                                   host_hash.c_str(),
                                   local_hash.c_str(),
                                   netplay::client_host_game_version().c_str(), VERSION,
                                   netplay::client_host_netplay_version().c_str(),
                                   netplay::netplay_version().c_str() ) );
        std::string local_tileset;
        if( get_options().has_option( "TILES" ) ) {
            local_tileset = get_option<std::string>( "TILES" );
        }
        mp_fat_log( string_format( "tiles: tileset host=%s local=%s",
                                   netplay::client_host_tileset().c_str(),
                                   local_tileset.c_str() ) );
        if( !host_hash.empty() && host_hash != local_hash ) {
            const std::string msg = string_format(
                                        "Data manifest mismatch: host=%s local=%s. Use the same mods and versions as the host.",
                                        host_hash.c_str(), local_hash.c_str() );
            mp_fat_log( "tiles: " + msg );
            netplay::client_set_join_error( msg );
            netplay::client_disconnect();
            return;
        }
        netplay::client_send_intent( "manifest_check", 0, {}, local_hash );
    }
}

/* ------------------------------------------------------------------ */
/* DDA MP v4.0: avatar bind flow                                       */
/* ------------------------------------------------------------------ */

/* Wait for the host's answer to a resume/profile request. Returns the
 * final bind state: 0 = connection dropped, 2 = accepted, 3 = denied,
 * -1 = timed out. */
static int avatar_wait_answer( int timeout_seconds )
{
    for( int i = 0; i < timeout_seconds * 10; ++i ) {
        std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
        const int st = netplay::client_avatar_bind_state();
        if( st == 2 || st == 3 ) {
            return st;
        }
        if( !netplay::client_is_connected() ) {
            return 0;
        }
    }
    return -1;
}

/* Build a freshly created avatar on this machine through the native
 * character creation UI, then offer its profile to the host. Returns
 * true when the host accepted the avatar. */
static bool avatar_create_flow( const std::string &nick )
{
    if( !DynamicDataLoader::get_instance().is_data_finalized() ) {
        popup( _( "The host world data is not loaded on this machine, "
                  "so a new avatar cannot be created here (watch mode only)." ) );
        return false;
    }

    // DDA MP v4.0a-214 test hook: headless avatar creation. The native
    // creator needs a user, and a client without a local world copy would
    // otherwise stop at a modal popup, which blocks automated runs.
    if( const char *auto_create = std::getenv( "DDA_MP_TEST_AVATAR_AUTO" );
        auto_create != nullptr && auto_create[0] != '\0' &&
        std::string( auto_create ) != "0" ) {
        avatar &auto_pc = get_avatar();
        auto_pc.name = nick;
        auto_pc.play_name = nick;
        // The default avatar never ran the creator, so its body map is empty
        // and the host would treat it as having no vital parts.
        auto_pc.set_body();
        auto_pc.set_all_parts_hp_to_max();
        // The default avatar never ran the creator, so speed_base is still 0;
        // a remote avatar with speed 0 can never spend a move point.
        auto_pc.set_speed_base( 100 );
        auto_pc.set_stamina( auto_pc.get_stamina_max() );
        auto_pc.set_moves( 100 );
        // DDA MP v4.0a-362: a freshly constructed avatar has last_updated at
        // turn zero. The host would then apply months of needs on its first
        // body update (dehydration, starvation, sleep deprivation). Stamp the
        // profile with the current world time before serializing it.
        auto_pc.set_last_updated( calendar::turn );
        // A bag gives the test avatar pockets; without one every i_add falls
        // back to wielding the item, which item-based goals do not see.
        item bag( itype_id( "backpack" ), calendar::turn );
        auto_pc.wear_item( bag, false );
        std::ostringstream aos;
        JsonOut ajo( aos );
        auto_pc.serialize( ajo );
        netplay::client_send_avatar_profile( nick, aos.str() );
        const int auto_st = avatar_wait_answer( 30 );
        if( auto_st == 2 ) {
            return true;
        }
        if( auto_st == 3 ) {
            popup( _( "The host refused the avatar: %s" ), netplay::client_avatar_error() );
        } else if( auto_st == 0 ) {
            popup( _( "The host disconnected." ) );
        } else {
            popup( _( "The host did not answer the avatar profile." ) );
        }
        return false;
    }

    // Character creation needs the host's world data, not a local copy of the
    // host's world directory: the fat client loads the host's mods into a
    // virtual world (v4.0a-122) and makes it the active world. Requiring that
    // world to be present in world_generator->get_all_worlds() rejected every
    // client that joined without a local save of the host world, i.e. exactly
    // the first join on a fresh install. Check the loaded data and the active
    // world instead.
    if( !DynamicDataLoader::get_instance().is_data_finalized() ||
        world_generator == nullptr || world_generator->active_world == nullptr ) {
        popup( _( "The host world data is not loaded on this machine, "
                  "so a new avatar cannot be created here (watch mode only)." ) );
        return false;
    }

    mp_fat_log( "join: native avatar creation in world '" +
                world_generator->active_world->world_name + "'" );
    avatar &pc = get_avatar();
    if( !pc.create( character_type::CUSTOM ) ) {
        // the user aborted the native creator, or the name clash prompt
        // was declined
        return false;
    }
    pc.add_profession_items();
    // DDA MP v4.0a-362: same stale-clock repair as the headless path.
    pc.set_last_updated( calendar::turn );
    std::ostringstream os;
    JsonOut jo( os );
    pc.serialize( jo );
    netplay::client_send_avatar_profile( nick, os.str() );

    const int st = avatar_wait_answer( 30 );
    if( st == 2 ) {
        return true;
    }
    if( st == 3 ) {
        popup( _( "The host refused the avatar: %s" ), netplay::client_avatar_error() );
    } else if( st == 0 ) {
        popup( _( "The host disconnected." ) );
    } else {
        popup( _( "The host did not answer the avatar profile." ) );
    }
    return false;
}

/* The client's own avatar join flow, run after the fat client loaded the
 * host's world data. The nickname comes from the join dialog (and is kept
 * between restarts in the client prefs). Asks the host for the avatar
 * registry, resumes an alive avatar (auto-picked when there is exactly one)
 * or goes straight to a fresh creation through the native creator UI. */
/* DDA MP v4.0a-216: the nickname of this session, kept so the client can
 * create a fresh character after death without reconnecting. */
static std::string mp_session_nick;

static bool run_avatar_join_flow( const std::string &use_nick )
{
    mp_session_nick = use_nick;
    netplay::client_send_avatar_list_req( use_nick );
    for( int i = 0; i < 150; ++i ) {
        std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
        if( !netplay::client_is_connected() ) {
            popup( _( "The host disconnected." ) );
            return false;
        }
        if( netplay::client_avatar_list_ready() ||
            netplay::client_avatar_bind_state() == 3 ) {
            break;
        }
        // the wait now ends as soon as the host answers the list request,
        // even when the world has no avatars at all (treated as "create")
    }
    if( !netplay::client_is_connected() ) {
        popup( _( "The host disconnected." ) );
        return false;
    }
    if( netplay::client_avatar_bind_state() == 3 ) {
        popup( _( "The host cut the avatar exchange short: %s" ),
               netplay::client_avatar_error() );
    }

    // DDA MP v4.0a-85: client_avatar_list() returns a copy, so keep values, not
    // pointers into the temporary (they used to dangle right after the loop).
    bool has_alive = false;
    for( const netplay::avatar_entry &e : netplay::client_avatar_list() ) {
        if( e.alive ) {
            has_alive = true;
            break;
        }
    }

    if( !has_alive ) {
        // v4.0a-1: no live avatar for this nick goes straight to creation
        return avatar_create_flow( use_nick );
    }

    // v4.0a-1: the host keeps one avatar per nick, so the client resumes
    // the first (only) living entry automatically - no choice is offered.
    netplay::client_send_avatar_resume( use_nick );

    const int st = avatar_wait_answer( 10 );
    if( st != 2 ) {
        if( st == 3 ) {
            popup( _( "Bind refused: %s" ), netplay::client_avatar_error() );
        } else if( st == 0 ) {
            popup( _( "The host disconnected." ) );
        } else {
            popup( _( "The host did not answer the avatar bind." ) );
        }
        // fall through into plain watch mode
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* join dialogs                                                        */
/* ------------------------------------------------------------------ */

/* client prefs: last host address + nickname, kept between game restarts */
static void join_load_prefs( std::string &addr, std::string &nick )
{
    try {
        std::string text;
        // PATH_INFO::config_dir() already ends with a slash
        const std::string cfg_path = PATH_INFO::config_dir() + "netplay_client.cfg";
        read_from_file_optional( cfg_path, [&]( std::istream &is ) {
            std::ostringstream ss;
            ss << is.rdbuf();
            text = ss.str();
        } );
        if( text.empty() ) {
            return;
        }
        JsonValue jsin = json_loader::from_string( text );
        JsonObject jo = jsin.get_object();
        jo.read( "address", addr );
        jo.read( "nick", nick );
        // DDA MP v4.0a-224: the default port moved from 25565 to 24224.
        // Migrate a saved address that still carries the old default so the
        // join and reconnect screens never show it again.
        static constexpr const char *OLD_PORT = ":25565";
        if( addr.size() > 6 && addr.compare( addr.size() - 6, 6, OLD_PORT ) == 0 ) {
            addr.replace( addr.size() - 6, 6, ":24224" );
        }
    } catch( ... ) {
        // missing/broken prefs: fall back to the defaults - never block joining
    }
}

static void join_save_prefs( const std::string &addr, const std::string &nick )
{
    try {
        // PATH_INFO::config_dir() already ends with a slash
        const std::string cfg_path = PATH_INFO::config_dir() + "netplay_client.cfg";
        write_to_file( cfg_path, [&]( std::ostream &os ) {
            JsonOut json( os );
            json.start_object();
            json.member( "address", addr );
            json.member( "nick", nick );
            json.end_object();
        } );
    } catch( ... ) { }
}

/* The join screen: host address, client nickname and a Connect item on one
 * screen. UP/DOWN moves the selection, typing edits the selected field and
 * ENTER on Connect starts the session; ESC cancels. The STRING_INPUT context
 * category reuses the engine's default text-editing bindings (ENTER/ESC/
 * BACKSPACE/UP/DOWN arrive from the default keybindings of that category). */
static bool join_fields_dialog( std::string &addr, std::string &nick )
{
    const int height = 11;
    const int width = 62;
    const int x_start = std::max( 0, ( TERMX - width ) / 2 );
    const int y_start = std::max( 0, ( TERMY - height ) / 2 );

    enum { SEL_ADDR = 0, SEL_NICK = 1, SEL_CONNECT = 2 };

    std::string fields[2] = { addr, nick };
    int sel = SEL_ADDR;

    input_context ctxt( "STRING_INPUT", keyboard_mode::keychar );
    ctxt.register_action( "TEXT.QUIT" );
    ctxt.register_action( "TEXT.CONFIRM" );
    ctxt.register_action( "TEXT.BACKSPACE" );
    ctxt.register_action( "TEXT.CLEAR" );
    ctxt.register_action( "UP" );
    ctxt.register_action( "DOWN" );
    ctxt.register_action( "ANY_INPUT" );

    // Append printable UTF-8 text to the currently selected field. Used both
    // for ordinary ANY_INPUT text and for the 2/8 keys that also match the
    // UP/DOWN bindings below.
    const auto append_field_text = [&fields, &sel]( const std::string &text ) {
        std::string &f = fields[sel];
        const char *str = text.c_str();
        int len = static_cast<int>( text.length() );
        while( len > 0 ) {
            const uint32_t ch = UTF8_getch( &str, &len );
            // mk_wcwidth filters out control characters
            if( mk_wcwidth( ch ) >= 0 && f.size() < 40 ) {
                f += utf32_to_utf8( ch );
            }
        }
    };

    while( true ) {
        ui_manager::redraw();

        catacurses::window win =
            catacurses::newwin( height, width, point( x_start, y_start ) );
        werase( win );
        draw_border( win, c_white, _( "Join by IP" ) );

        mvwprintw( win, point( 2, 2 ), "%s%s",
                   sel == SEL_ADDR ? "> " : "  ", _( "Host address:" ) );
        mvwprintw( win, point( 20, 2 ), "%s", fields[0].c_str() );
        mvwprintw( win, point( 2, 4 ), "%s%s",
                   sel == SEL_NICK ? "> " : "  ", _( "Your nickname:" ) );
        mvwprintw( win, point( 20, 4 ), "%s", fields[1].c_str() );
        // the connect button, as its own selectable item
        mvwprintw( win, point( 2, 7 ), "%s",
                   sel == SEL_CONNECT ? "> [ Connect ] <" : "  [ Connect ]" );
        mvwprintw( win, point( 2, height - 2 ),
                   netplay::fork_text( "<UP>/<DOWN>: select   <ENTER>: connect   <ESC>: cancel" ) );

        wnoutrefresh( win );

        const std::string action = ctxt.handle_input();
        const input_event ev = ctxt.get_raw_input();
        if( action == "TEXT.QUIT" ) {
            return false;
        }
        if( action == "UP" || action == "DOWN" ) {
            // DDA MP v4.0a-382: the default keybindings also map "8"/"2" to
            // UP/DOWN, which made those digits impossible to type in the host
            // address. While a text field is selected, a key that produced
            // printable text is input, not navigation; use the arrow keys to
            // move between fields.
            if( sel != SEL_CONNECT && !ev.text.empty() ) {
                append_field_text( ev.text );
                continue;
            }
            // wrap: UP 0 -> 2, DOWN 2 -> 0
            sel = action == "UP" ? ( sel + 3 - 1 ) % 3 : ( sel + 1 ) % 3;
            continue;
        }
        if( action == "TEXT.CONFIRM" ) {
            if( fields[0].empty() ) {
                popup( netplay::fork_text( "The host address can not be empty." ) );
                continue;
            }
            addr = fields[0];
            nick = fields[1].empty() ? std::string( "player" ) : fields[1];
            return true;
        }
        if( sel == SEL_CONNECT ) {
            // editing keys do nothing while the connect button is selected
            continue;
        }
        if( action == "TEXT.BACKSPACE" ) {
            std::string &f = fields[sel];
            if( !f.empty() ) {
                f.pop_back();
            }
            continue;
        }
        if( action == "TEXT.CLEAR" ) {
            fields[sel].clear();
            continue;
        }
        if( action == "ANY_INPUT" && !ev.text.empty() ) {
            append_field_text( ev.text );
            continue;
        }
    }
}

void show_join_dialog()
{
    std::string addr = "127.0.0.1";
    std::string nick = "player";
    join_load_prefs( addr, nick );

    if( !join_fields_dialog( addr, nick ) ) {
        return; // cancelled
    }
    join_save_prefs( addr, nick );

    if( !netplay::client_connect( addr ) ) {
        popup( netplay::fork_text( "Could not connect: the host rejected the connection." ) );
        return;
    }

    // A brief welcome is likely streaming immediately; blocking poll.
    for( int i = 0; i < 50 && !client_is_connected(); i++ ) {
        std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
    }
    if( !client_is_connected() ) {
        const std::string reason = client_deny_reason();
        if( reason.empty() ) {
            popup( netplay::fork_text( "Connection refused: host unreachable." ) );
        } else {
            popup( string_format( netplay::fork_text( "Connection refused: %s" ), reason ) );
        }
        return;
    }

    // DDA MP v4.0a-224: store the address with the port that was actually
    // used, so the disconnect screen and reconnect show "host:24224" even if
    // the player typed only the host name.
    join_save_prefs( client_last_address(), nick );

    // DDA MP v3.9: ask for the current picture right after the WELCOME -
    // the host answers while the client loads its world data, so the view
    // loop starts with a frame already buffered and shows tiles instantly.
    // If the host plays during the load, its tick snapshots keep the buffer
    // fresh; the view loop's own request loop stays as a fallback.
    netplay::client_request_snapshot();

    // DDA MP fat client: the host announced its world in WELCOME. Load its
    // mod data now — before entering the fullscreen view — so the loading
    // starts immediately upon the user's join confirmation, not after the
    // first input is pumped in the view loop.
    fat_client_load_data();

    // DDA MP v4.0: the client binds to its own avatar (resume an existing
    // one or create a fresh one through the native creator UI) before the
    // fullscreen view session starts.
    run_avatar_join_flow( nick );

#if defined(TILES)
    // DDA MP v3.9: load the replay tileset now, while the loading screen
    // still owns the window. The view loop would otherwise create it on its
    // first tile frame - multi seconds with the stale main-menu frame
    // sitting on the glass. create() is idempotent (shared instance).
    if( netplay::client_is_connected() ) {
        netplay::tiles_backend_create();
    }
#endif

    run_view_loop();
    netplay::client_disconnect();
}

/* DDA MP v4.0a-94 test hook: the same post-connect steps the join dialog runs,
 * without any GUI. Enabled by DDA_MP_TEST_AVATAR=<nick> together with
 * --mpclient, so automated runs can bind an avatar and exercise the client UI. */
void client_bootstrap_session( const std::string &nick )
{
    mp_fat_log( "join: bootstrap enter" );
    // The world list is normally populated by the main menu; the CLI shortcut
    // runs before it, so scan the save dirs here or the host's world cannot be
    // found. Prompts stay suppressed: a broken local world must never put a
    // modal over the join flow (the client falls back to snapshot drawing).
    if( world_generator && world_generator->get_all_worlds().empty() ) {
        mp_fat_log( "join: scanning local worlds" );
        debug_suppress_prompts( true );
        world_generator->init();
        debug_suppress_prompts( false );
    }
    mp_fat_log( "join: local world scan done" );
    client_request_snapshot();
    fat_client_load_data();
    mp_fat_log( "join: fat client data done" );
    run_avatar_join_flow( nick );
    mp_fat_log( "join: avatar flow done" );
#if defined(TILES)
    // Same as the join dialog: create the replay tileset while the loading
    // screen still owns the window, otherwise the map area stays black until
    // (and unless) the view loop gets the tileset in place.
    if( netplay::client_is_connected() ) {
        netplay::tiles_backend_create();
        mp_fat_log( "join: replay tileset requested" );
    }
#endif
}

/* ------------------------------------------------------------------ */
/* remote viewer / remote console                                      */
/* ------------------------------------------------------------------ */

/// Escaped-session dialog: offer to reconnect to the same host address.
static bool ask_reconnect( const std::string &addr )
{
    input_context ctxt( "NETPLAY_RECONNECT", keyboard_mode::keycode );
    ctxt.register_action( "CONFIRM" );
    ctxt.register_action( "QUIT" );

    while( true ) {
        ui_manager::redraw();

        const int height = 6;
        const int width = 60;
        const int x_start = std::max( 0, ( TERMX - width ) / 2 );
        const int y_start = std::max( 0, ( TERMY - height ) / 2 );

        catacurses::window win =
            catacurses::newwin( height, width, point( x_start, y_start ) );

        werase( win );
        draw_border( win, c_red, _( "Disconnected" ) );
        mvwprintw( win, point( 2, 2 ), _( "Connection to %s lost." ), addr );
        mvwprintw( win, point( 2, 3 ), _( "<ENTER>: reconnect   <ESC>: exit" ) );

        wnoutrefresh( win );

        const std::string action = ctxt.handle_input();
        if( action == "CONFIRM" ) {
            return true;
        } else if( action == "QUIT" ) {
            return false;
        }
    }
}

/// Decode a wire color: 0..15 = base_color index (bold encoded as +8, same
/// encoding cursesport uses in its cell grid); anything else is treated as a
/// legacy ncurses pair index.
static nc_color decode_cell_color( int v )
{
    static const std::array<nc_color, 16> base16 = {{
        c_black, c_red, c_green, c_brown, c_blue, c_magenta, c_cyan,
        c_light_gray, c_dark_gray, c_light_red, c_light_green, c_yellow,
        c_light_blue, c_pink, c_light_cyan, c_white
    }};
    if( v >= 0 && v < 16 ) {
        return base16[v];
    }
    return nc_color::from_color_pair_index( v );
}

static long key_to_remote( const std::string &action )
{
    // v1 maps a fixed action namespace to neutral codes.
    if( action == "LEFT" )  { return 1; }
    if( action == "RIGHT" ) { return 2; }
    if( action == "UP" )    { return 3; }
    if( action == "DOWN" )  { return 4; }
    // DDA MP v4.0a-117: ENTER is the action-menu key (ACTION_ACTIONMENU). It
    // used to be forwarded as a raw CONFIRM key, which the host swallows, so
    // the action menu could not be opened at all. Leave it to the default
    // context mapping below.
    if( action == "RIGHTUP" )   { return 12; }
    if( action == "RIGHTDOWN" ) { return 13; }
    if( action == "LEFTUP" )    { return 14; }
    if( action == "LEFTDOWN" )  { return 15; }
    return 0; // no map
}

namespace {
/* DDA MP v4.0a-8: the client owns the sidebar layout. The host only sends
 * "key=value" lines; parsing and drawing live here. */
struct mp_sheet_data {
    std::string name;
    std::string wield;
    int hp = 0;
    int hp_max = 0;
    int stam = 0;
    int stam_max = 0;
    int pain = 0;
    int sleepy = 0;
    int hunger = 0;
    int thirst = 0;
    int str = 0;
    int dex = 0;
    int intel = 0;
    int per = 0;
    int wear = 0;
    int turn = 0; // world turn for message ageing
    int speed = 0;
    int moves = 0;
    int morale = 0;
    std::string effects;
    // body part -> "cur/max"
    std::map<std::string, std::string> parts;
    bool valid = false;
};

mp_sheet_data mp_parse_sheet( const std::string &text )
{
    mp_sheet_data d;
    std::istringstream iss( text );
    std::string line;
    while( std::getline( iss, line ) ) {
        const std::size_t eq = line.find( '=' );
        if( eq == std::string::npos ) {
            continue;
        }
        const std::string k = line.substr( 0, eq );
        const std::string v = line.substr( eq + 1 );
        auto to_int = [&v]( int &dst ) {
            try {
                dst = std::stoi( v );
            } catch( ... ) {
                // keep the previous value on malformed payloads
            }
        };
        if( k == "name" ) {
            d.name = v;
        } else if( k == "wield" ) {
            d.wield = v;
        } else if( k == "hp" ) {
            to_int( d.hp );
        } else if( k == "hp_max" ) {
            to_int( d.hp_max );
        } else if( k == "stam" ) {
            to_int( d.stam );
        } else if( k == "stam_max" ) {
            to_int( d.stam_max );
        } else if( k == "pain" ) {
            to_int( d.pain );
        } else if( k == "sleepy" ) {
            to_int( d.sleepy );
        } else if( k == "hunger" ) {
            to_int( d.hunger );
        } else if( k == "thirst" ) {
            to_int( d.thirst );
        } else if( k == "str" ) {
            to_int( d.str );
        } else if( k == "dex" ) {
            to_int( d.dex );
        } else if( k == "int" ) {
            to_int( d.intel );
        } else if( k == "per" ) {
            to_int( d.per );
        } else if( k == "wear" ) {
            to_int( d.wear );
        } else if( k == "turn" ) {
            to_int( d.turn );
        } else if( k == "speed" ) {
            to_int( d.speed );
        } else if( k == "moves" ) {
            to_int( d.moves );
        } else if( k == "morale" ) {
            to_int( d.morale );
        } else if( k == "effects" ) {
            d.effects = v;
        } else if( k.rfind( "hp_", 0 ) == 0 ) {
            d.parts[k.substr( 3 )] = v;
        }
    }
    d.valid = !d.name.empty();
    return d;
}

std::string mp_bar( int v, int max, int w = 10 )
{
    if( max <= 0 ) {
        max = 1;
    }
    int fill = v <= 0 ? 0 : ( v * w ) / max;
    if( fill > w ) {
        fill = w;
    }
    std::string s = "[";
    for( int i = 0; i < w; ++i ) {
        s += i < fill ? '#' : '-';
    }
    s += ']';
    return s;
}

/* DDA MP v4.0a-10: the sidebar as plain text lines (client-owned layout). */
std::vector<std::string> mp_sheet_lines( const mp_sheet_data &d )
{
    std::vector<std::string> out;
    out.push_back( d.name );
    static const char *const part_ids[] = { "head", "torso", "arm_l", "arm_r", "leg_l", "leg_r" };
    static const char *const part_labels[] = {
        "Head", "Torso", "Left Arm", "Right Arm", "Left Leg", "Right Leg"
    };
    for( int i = 0; i < 6; i++ ) {
        const auto it = d.parts.find( part_ids[i] );
        out.push_back( string_format( "%-11s %s", _( part_labels[i] ),
                                      it == d.parts.end() ? "-" : it->second ) );
    }
    out.emplace_back();
    out.push_back( string_format( "%s %s %d/%d", _( "HP" ), mp_bar( d.hp, d.hp_max ), d.hp, d.hp_max ) );
    out.push_back( string_format( "%s %s %d/%d", _( "Stamina" ), mp_bar( d.stam, d.stam_max ),
                                  d.stam, d.stam_max ) );
    out.emplace_back();
    out.push_back( string_format( "%s %d", _( "Pain" ), d.pain ) );
    out.push_back( string_format( "%s %d", _( "Sleepiness" ), d.sleepy ) );
    out.push_back( string_format( "%s %d", _( "Hunger" ), d.hunger ) );
    out.push_back( string_format( "%s %d", _( "Thirst" ), d.thirst ) );
    out.push_back( string_format( "%s %d", _( "Morale" ), d.morale ) );
    out.emplace_back();
    out.push_back( string_format( "%s %d", _( "Strength" ), d.str ) );
    out.push_back( string_format( "%s %d", _( "Dexterity" ), d.dex ) );
    out.push_back( string_format( "%s %d", _( "Intelligence" ), d.intel ) );
    out.push_back( string_format( "%s %d", netplay::fork_text( "Perception" ), d.per ) );
    out.push_back( string_format( "%s %d", _( "Speed" ), d.speed ) );
    out.push_back( string_format( "%s %d", _( "Moves" ), d.moves ) );
    out.emplace_back();
    out.push_back( _( "Weapon" ) );
    out.push_back( d.wield.empty() ? "-" : d.wield );
    out.push_back( string_format( "%s %d", _( "Worn" ), d.wear ) );
    if( !d.effects.empty() ) {
        out.emplace_back();
        std::istringstream eff( d.effects );
        std::string e;
        while( std::getline( eff, e, ';' ) ) {
            out.push_back( e );
        }
    }
    return out;
}
} // namespace

/* DDA MP v4.0a-16: overlay inventory, laid out like the host window. Data
 * comes from parse_inv_entries() (identical fields the host adapter produced),
 * so the client draws the same rows without owning any live items. */
static std::string mp_clip_text( const std::string &s, float max_w )
{
    if( max_w <= 0.0f ) {
        return std::string();
    }
    if( ImGui::CalcTextSize( s.c_str() ).x <= max_w ) {
        return s;
    }
    std::string out = s;
    while( !out.empty() && ImGui::CalcTextSize( ( out + "..." ).c_str() ).x > max_w ) {
        out.pop_back();
        while( !out.empty() && ( static_cast<unsigned char>( out.back() ) & 0xC0 ) == 0x80 ) {
            out.pop_back();
        }
    }
    return out + "...";
}

static std::string mp_fmt_kg( long g )
{
    char b[48];
    std::snprintf( b, sizeof( b ), "%.2f kg", static_cast<double>( g ) / 1000.0 );
    return b;
}

static std::string mp_fmt_l( long ml )
{
    char b[48];
    std::snprintf( b, sizeof( b ), "%.2f L", static_cast<double>( ml ) / 1000.0 );
    return b;
}

static std::string mp_fmt_cm( int mm )
{
    char b[48];
    std::snprintf( b, sizeof( b ), "%.1f cm", static_cast<double>( mm ) / 10.0 );
    return b;
}

/// Rows belonging to the left (worn/wielded) column, refreshed every draw so
/// the input handler can jump between columns.
static int mp_inv_split = 0;

/* DDA MP v4.0a-35: throw targeting. The client draws its own crosshair over
 * the streamed canvas and sends the tile offset; the host performs the throw
 * with Character::throw_item so range/blocking rules stay authoritative. */
static bool mp_throw_active = false;
static std::string mp_throw_uid;
static int mp_throw_dx = 1;
static int mp_throw_dy = 0;
/* DDA MP v4.0a-150: netplay-native look/fire cursor. The stock look_around()
 * and target UI block on a game window the view loop does not present, so the
 * client only saw a frozen screen. These modes draw the reticle and tile info
 * straight onto the streamed canvas and send the final offset to the host. */
enum class mp_cursor_mode : int {
    none = 0,
    look,
    fire,
    spell,
    /// DDA MP v4.0a-246: the tile the client's 's' will smash.
    smash
};
static mp_cursor_mode mp_cursor = mp_cursor_mode::none;
static std::string mp_pending_spell;
static std::string mp_last_spell;
static int mp_last_spell_dx = 0;
static int mp_last_spell_dy = 0;
static int mp_cursor_dx = 0;
static int mp_cursor_dy = 0;
/// DDA MP v4.0a-248: vertical look offset (x can look one z-level up/down).
static int mp_view_dz = 0;
/// DDA MP v4.0a-331: 'e' shows the host's choose_adjacent_highlight prompt:
/// the same message and highlighted tiles, then the chosen direction goes to
/// the host as an examine_at intent.
static bool mp_examine_prompt = false;
static std::string mp_examine_text;
static bool mp_examine_pickup = false;
static void mp_start_examine_prompt( bool with_pickup );
/// DDA MP v4.0a-246: the fire cursor is aimed with a reach weapon (spear)
/// rather than a gun; confirm sends a reach attack instead of a shot.
static bool mp_fire_reach = false;
/// DDA MP v4.0a-321: the same cursor aimed at a vehicle turret sends a turret
/// fire command instead of the avatar's weapon shot. Mode: 0 = single turret,
/// 1 = all manual turrets, 2 = override automatic turrets.
static bool mp_fire_turret = false;
static int mp_fire_turret_mode = 0;
static bool mp_look_fast_scroll = false;

/* Tile under the look/fire/throw reticle. The snapshot origin is the pivot
 * cell (frame centre), not the frame's top-left. */
static bool mp_cursor_target( const snapshot &snap, tripoint_abs_ms &ap,
                              tripoint_bub_ms &lp )
{
    if( mp_cursor == mp_cursor_mode::none && !mp_throw_active ) {
        return false;
    }
    // The reticle is always offset from the CHARACTER, never from the frame:
    // in look mode the camera moves to the reticle locally (from the client's
    // own mirror map), while aiming keeps the camera on the character.
    const int rdx = mp_throw_active ? mp_throw_dx : mp_cursor_dx;
    const int rdy = mp_throw_active ? mp_throw_dy : mp_cursor_dy;
    const int rdz = ( !mp_throw_active && mp_cursor == mp_cursor_mode::look ) ? mp_view_dz : 0;
    ap = get_avatar().pos_abs() + tripoint_rel_ms( rdx, rdy, rdz );
    map &here = get_map();
    lp = here.get_bub( ap );
    return here.inbounds( lp );
}

static void mp_inv_log( const std::string &msg );

static void mp_begin_client_fire()
{
    const item_location weapon = get_avatar().get_wielded_item();
    if( !weapon ) {
        mp_inv_log( "fire: nothing wielded" );
        return;
    }
    // DDA MP v4.0a-246: the host's fire() uses a reach weapon (spear) for a
    // reach attack target UI; mirror that with the client's own reticle.
    mp_fire_reach = false;
    mp_fire_turret = false;
    mp_fire_turret_mode = 0;
    if( weapon->is_gun() ) {
        // gun target UI
    } else if( weapon->current_reach_range( get_avatar() ).first > 1 ) {
        mp_fire_reach = true;
    } else {
        mp_inv_log( "fire: wielded item is neither a gun nor a reach weapon" );
        return;
    }
    mp_cursor = mp_cursor_mode::fire;
    mp_cursor_dx = 0;
    mp_cursor_dy = 0;
}
static float mp_canvas_cx = 0.0f;
static float mp_canvas_cy = 0.0f;
static float mp_canvas_tw = 0.0f;
static float mp_canvas_th = 0.0f;
/// Width of the sidebar overlay, used by the legacy replay layout.
static float mp_sb_overlay_w = 0.0f;

/* DDA MP v4.0a-244: vehicle parts of the latest streamed frame. The native
 * renderer draws vehicles from the map's vehicle objects, which the mirror
 * does not have; queue the tileset's own vpart override instead. */
struct mp_cached_vpart {
    tripoint_abs_ms pos = tripoint_abs_ms::zero;
    std::string id;
    std::string variant;
    int sub = 0;   // 1 = open, 2 = broken, 0 = closed
    int rot = 0;   // 0..3, the host's angle_to_dir4
};
static std::vector<mp_cached_vpart> mp_vparts_cache;
/* DDA MP v4.0a-252: origin of the snapshot the cache was built from, so a
 * one-off empty vehicle section does not make a whole car blink out. */
static int mp_vparts_ox = 0;
static int mp_vparts_oy = 0;
static int mp_vparts_oz = 0;
static int mp_vparts_vdx = 0;
static int mp_vparts_vdy = 0;
static bool mp_vparts_have_origin = false;
static bool mp_vparts_last_nonempty = false;
static bool mp_vparts_held = false;
/* DDA MP v4.0a-41: aiming view-model. The client has no game map, so the
 * snapshot supplies the only facts the stock target_ui needs for a throw:
 * terrain blocking (smooth-light barrier bit) and creature ids. */
static std::vector<uint8_t> mp_aim_flags;
static std::vector<std::string> mp_aim_critters;
static std::vector<int> mp_aim_light;
static std::vector<uint32_t> mp_aim_glyphs;
static std::vector<uint8_t> mp_aim_badges;
static int mp_aim_w = 0;
static int mp_aim_h = 0;
/* DDA MP v4.0a-232: view offset the stored aim arrays were built with (the
 * throw cursor scrolls the camera, so the target cell is not at frame centre). */
static int mp_aim_view_dx = 0;
static int mp_aim_view_dy = 0;
static std::unique_ptr<npc> mp_aim_char;
static item mp_aim_item;
static std::vector<std::string> mp_client_aim_lines;
static std::string mp_char_json_cache;
static netplay::minimap_frame mp_aim_minimap;
static std::vector<netplay::aim_target> mp_aim_targets;
/* DDA MP v4.0a-239: item descriptors arrive per frame and are applied to the
 * mirror map, so the renderer draws items/layers/badges itself. */
static std::string mp_throw_name;
static int mp_throw_range = 1;
static std::string mp_aim_text;
/* World origin of the last snapshot (absolute coords of the session avatar). */
static int mp_origin_x = 0;
static int mp_origin_y = 0;
static int mp_origin_z = 0;
static bool mp_have_origin = false;

/// DDA MP v4.0a-179: the inventory packet carries the host's localized
/// category header plus the stable category id. Resolve the id against the
/// client's own data so a Russian client reading an English host still gets
/// Russian category headers.
static std::string mp_local_category( const netplay::inv_entry_view &e )
{
    if( e.category_id.empty() ) {
        return e.category;
    }
    for( const item_category &cat : item_category::get_all() ) {
        if( cat.get_id().str() == e.category_id ) {
            return cat.name_header();
        }
    }
    return e.category;
}

static void mp_overlay_inventory( const std::string &text, bool open, int &sel, int &scroll )
{
    if( !imclient || !open ) {
        return;
    }
    const netplay::inv_packet pkt = netplay::parse_inv_packet( text );
    const std::vector<netplay::inv_entry_view> &items = pkt.entries;
    ( void )scroll; // scrolling now follows the selection
    netplay::overlay_begin();
    const ImGuiIO &io = ImGui::GetIO();
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    const float fs = ImGui::GetFontSize();
    const float lh = ImGui::GetTextLineHeight();
    const float pad = fs * 0.8f;
    const float iw = std::min( io.DisplaySize.x - pad * 2.0f, 1100.0f );
    const float ih = std::min( io.DisplaySize.y - pad * 2.0f, 700.0f );
    const float ix = ( io.DisplaySize.x - iw ) / 2.0f;
    const float iy = ( io.DisplaySize.y - ih ) / 2.0f;
    const float hdr_h = lh * 2.9f;
    const float foot_h = lh * 1.9f;

    // Frame and header band.
    dl->AddRectFilled( ImVec2( ix, iy ), ImVec2( ix + iw, iy + ih ), IM_COL32( 8, 10, 10, 255 ) );
    dl->AddRectFilled( ImVec2( ix, iy ), ImVec2( ix + iw, iy + hdr_h ), IM_COL32( 24, 28, 28, 255 ) );
    dl->AddRect( ImVec2( ix, iy ), ImVec2( ix + iw, iy + ih ), IM_COL32( 170, 180, 175, 255 ), 0.0f, 0, 2.0f );
    dl->AddLine( ImVec2( ix, iy + hdr_h ), ImVec2( ix + iw, iy + hdr_h ),
                 IM_COL32( 110, 120, 115, 255 ) );

    const ImU32 col_title = IM_COL32( 240, 240, 240, 255 );
    const ImU32 col_dim = IM_COL32( 145, 150, 145, 255 );
    const ImU32 col_stat = IM_COL32( 180, 205, 185, 255 );
    const ImU32 col_section = IM_COL32( 160, 190, 205, 255 );
    const ImU32 col_qty = IM_COL32( 165, 190, 170, 255 );
    const ImU32 col_sel = IM_COL32( 42, 74, 62, 255 );
    const ImU32 col_detail = IM_COL32( 160, 175, 160, 255 );

    // Header line 1: title, hint underneath, stats right-aligned on two rows
    // (same information the host prints above its columns).
    const float h1 = iy + pad * 0.35f;
    dl->AddText( ImVec2( ix + pad, h1 ), col_title, _( "Inventory" ) );
    {
        const std::string hint = ( pkt.header.hotkeys_total > 0 ) ?
                                 string_format( netplay::fork_text( "Item hotkeys assigned: %d/%d" ),
                                                pkt.header.hotkeys_assigned, pkt.header.hotkeys_total ) :
                                 string_format( netplay::fork_text( "Items: %d" ), static_cast<int>( items.size() ) );
        dl->AddText( ImVec2( ix + pad, h1 + lh ), col_dim, hint.c_str() );
    }
    {
        const std::string s1 = string_format( "%s %s/%s", _( "Total Volume:" ),
                                              mp_fmt_l( pkt.header.volume_ml ).c_str(),
                                              mp_fmt_l( pkt.header.volume_cap_ml ).c_str() );
        const std::string s2 = string_format( "%s %s/%s   %s %s %s", _( "Total Weight:" ),
                                              mp_fmt_kg( pkt.header.weight_g ).c_str(),
                                              mp_fmt_kg( pkt.header.weight_cap_g ).c_str(),
                                              _( "Largest Space" ),
                                              mp_fmt_l( pkt.header.large_free_ml ).c_str(),
                                              mp_fmt_cm( pkt.header.large_free_len_mm ).c_str() );
        const float w1 = ImGui::CalcTextSize( s1.c_str() ).x;
        const float w2 = ImGui::CalcTextSize( s2.c_str() ).x;
        dl->AddText( ImVec2( ix + iw - pad - w1, h1 ), col_stat, s1.c_str() );
        dl->AddText( ImVec2( ix + iw - pad - w2, h1 + lh ), col_stat, s2.c_str() );
    }

    // Two host-like columns: wielded/worn gear on the left, carried on the right.
    // Top-level entries are grouped by the host's category ordering, while a
    // container keeps its nested contents directly underneath (depth > 0).
    auto build_rows = [&]( bool gear ) {
        std::vector<std::vector<const netplay::inv_entry_view *>> blocks;
        for( std::size_t i = 0; i < items.size(); i++ ) {
            const netplay::inv_entry_view &e = items[i];
            if( e.depth != 0 || ( e.wielded || e.worn ) != gear ) {
                continue;
            }
            std::vector<const netplay::inv_entry_view *> blk;
            blk.push_back( &e );
            for( std::size_t j = i + 1; j < items.size() && items[j].depth > 0; j++ ) {
                blk.push_back( &items[j] );
            }
            blocks.push_back( std::move( blk ) );
        }
        std::sort( blocks.begin(), blocks.end(),
        []( const std::vector<const netplay::inv_entry_view *> &a,
        const std::vector<const netplay::inv_entry_view *> &b ) {
            const netplay::inv_entry_view *x = a.front();
            const netplay::inv_entry_view *y = b.front();
            if( x->category_rank != y->category_rank ) {
                return x->category_rank < y->category_rank;
            }
            if( x->category != y->category ) {
                return x->category < y->category;
            }
            return x->name < y->name;
        } );
        std::vector<const netplay::inv_entry_view *> out;
        for( const auto &blk : blocks ) {
            out.insert( out.end(), blk.begin(), blk.end() );
        }
        return out;
    };
    std::vector<const netplay::inv_entry_view *> worn_rows = build_rows( true );
    std::vector<const netplay::inv_entry_view *> carried_rows = build_rows( false );
    std::vector<const netplay::inv_entry_view *> all_rows = worn_rows;
    all_rows.insert( all_rows.end(), carried_rows.begin(), carried_rows.end() );
    const int total = static_cast<int>( all_rows.size() );
    sel = total <= 0 ? 0 : std::min( std::max( sel, 0 ), total - 1 );

    const float body_top = iy + hdr_h + pad * 0.45f;
    const float body_bot = iy + ih - foot_h;
    const float gap = pad;
    const float col_w = ( iw - pad * 2.0f - gap ) / 2.0f;
    const float lx = ix + pad;
    const float rx = lx + col_w + gap;
    dl->AddLine( ImVec2( rx - gap * 0.5f, body_top ), ImVec2( rx - gap * 0.5f, body_bot ),
                 IM_COL32( 70, 80, 75, 255 ) );

    const int worn_n = static_cast<int>( worn_rows.size() );
    mp_inv_split = worn_n;
    const netplay::inv_entry_view *chosen = sel < total ? all_rows[sel] : nullptr;

    // DDA MP v4.0a-179: the host sends display names in ITS language. The
    // client's avatar mirror holds a full copy of the same items (tagged with
    // the stable mp_uid), so render the mirror's name instead. That keeps
    // damage/ammo/mod details intact but lets the client's own catalog
    // translate them. Items without a mirror (pickup rows) keep the host name.
    std::unordered_map<std::string, std::string> mp_mirror_names;
    for( item *it : get_avatar().inv_dump() ) {
        if( it == nullptr ) {
            continue;
        }
        const std::string uid = it->get_var( "mp_uid", std::string() );
        if( !uid.empty() ) {
            mp_mirror_names[uid] = netplay::inv_strip_tags(
                                       it->display_name( it->count(), false ) );
        }
    }
    const auto mp_local_item_name = [&]( const netplay::inv_entry_view & e ) -> std::string {
        const auto it = mp_mirror_names.find( e.uid );
        return it != mp_mirror_names.end() ? it->second : e.name;
    };

    auto draw_column = [&]( float x, const std::vector<const netplay::inv_entry_view *> &rows, int base ) {
        float y = body_top;
        const bool active = sel >= base && sel < base + static_cast<int>( rows.size() );
        const int idx = active ? sel - base : 0;
        // Keep the selection visible; leave room for the expanded details.
        const int cap = std::max( 1, static_cast<int>( ( body_bot - y ) / lh ) - 3 );
        const int first = active ? std::max( 0, idx - cap + 1 ) : 0;
        if( first > 0 ) {
            dl->AddText( ImVec2( x, y ), col_dim, string_format( "... %d", first ).c_str() );
            y += lh;
        }
        std::string last_cat;
        for( int i = first; i < static_cast<int>( rows.size() ); i++ ) {
            const netplay::inv_entry_view *e = rows[i];
            // Category header row, like the host's "Инструменты"/"Носимые Вещи".
            if( e->depth == 0 && e->category != last_cat && !e->category.empty() ) {
                if( y + lh * 1.35f > body_bot ) {
                    return;
                }
                if( !last_cat.empty() ) {
                    y += lh * 0.25f;
                }
                dl->AddRectFilled( ImVec2( x - fs * 0.35f, y - lh * 0.1f ),
                                   ImVec2( x + col_w, y + lh * 1.0f ), IM_COL32( 30, 40, 48, 255 ) );
                dl->AddText( ImVec2( x, y ), col_section, mp_local_category( *e ).c_str() );
                last_cat = e->category;
                y += lh * 1.15f;
            }
            if( y + lh > body_bot ) {
                dl->AddText( ImVec2( x, y ), col_dim,
                             string_format( "... +%d", static_cast<int>( rows.size() ) - i ).c_str() );
                return;
            }
            const bool is_sel = base + i == sel;
            const ImU32 col = cataimgui::ImU32_from_color( decode_cell_color( e->color_index ) );
            if( is_sel ) {
                dl->AddRectFilled( ImVec2( x - fs * 0.35f, y - lh * 0.12f ),
                                   ImVec2( x + col_w, y + lh * 1.05f ), col_sel );
            }
            // Inventory letter column (the host prints it at the row start).
            if( e->depth == 0 && e->invlet != '\0' ) {
                const char ib[2] = { e->invlet, '\0' };
                dl->AddText( ImVec2( x, y ), IM_COL32( 225, 215, 150, 255 ), ib );
            }
            std::string qty;
            if( e->count > 1 ) {
                qty = string_format( "%dx", e->count );
            }
            const std::string wstr = mp_fmt_kg( e->weight_g );
            qty += ( qty.empty() ? "" : "  " ) + wstr;
            const float qw = ImGui::CalcTextSize( qty.c_str() ).x;
            const float indent = static_cast<float>( e->depth ) * fs * 1.1f;
            const float name_x = x + fs * 1.15f + indent;
            const float name_w = col_w - ( name_x - x ) - qw - fs * 0.9f;
            const std::string nm = mp_clip_text(
                                       ( e->depth > 0 ? "> " : "" ) + mp_local_item_name( *e ), name_w );
            dl->AddText( ImVec2( name_x, y ), col, nm.c_str() );
            dl->AddText( ImVec2( x + col_w - qw, y ), col_qty, qty.c_str() );
            y += lh;
            if( is_sel ) {
                // Inline details, like the host expands the highlighted entry.
                std::string d1 = string_format( "%s %s   %s %s", _( "Weight" ),
                                                mp_fmt_kg( e->weight_g ).c_str(), netplay::fork_text( "Volume" ),
                                                mp_fmt_l( e->volume_ml ).c_str() );
                if( e->side_mm > 0 ) {
                    d1 += "   " + string_format( "%s %s", netplay::fork_text( "Longest side" ),
                                                 mp_fmt_cm( e->side_mm ).c_str() );
                }
                std::string d2 = mp_local_category( *e );
                if( e->charges != 0 ) {
                    d2 += ( d2.empty() ? "" : "   " ) + string_format( "%s %d", _( "Charges" ), e->charges );
                }
                if( e->container ) {
                    d2 += ( d2.empty() ? "" : "   " ) + std::string( _( "Container" ) );
                }
                if( y + lh * 1.2f < body_bot ) {
                    dl->AddText( ImVec2( x + fs * 0.6f, y ), col_detail,
                                 mp_clip_text( d1, col_w - fs * 0.6f ).c_str() );
                    y += lh;
                }
                if( !d2.empty() && y + lh * 1.2f < body_bot ) {
                    dl->AddText( ImVec2( x + fs * 0.6f, y ), col_detail,
                                 mp_clip_text( d2, col_w - fs * 0.6f ).c_str() );
                    y += lh;
                }
            }
        }
    };

    draw_column( lx, worn_rows, 0 );
    draw_column( rx, carried_rows, worn_n );
    if( items.empty() ) {
        dl->AddText( ImVec2( lx, body_top + lh * 1.6f ), col_dim, _( "(empty)" ) );
    }

    // Footer hints.
    const float fy = iy + ih - foot_h + lh * 0.35f;
    dl->AddLine( ImVec2( ix + pad, fy - lh * 0.3f ), ImVec2( ix + iw - pad, fy - lh * 0.3f ),
                 IM_COL32( 70, 80, 75, 255 ) );
    dl->AddText( ImVec2( ix + pad, fy ), col_dim,
                 netplay::fork_text( "[Esc] close   [Up/Down] select   [Tab] column   [PgUp/PgDn] page" ).c_str() );
    if( chosen != nullptr ) {
        const std::string right = string_format( "%s: %s", _( "Category" ),
                                                 mp_local_category( *chosen ).c_str() );
        const float rw = ImGui::CalcTextSize( right.c_str() ).x;
        dl->AddText( ImVec2( ix + iw - pad - rw, fy ), col_dim, right.c_str() );
    }

    netplay::overlay_end();
}

/* DDA MP: debug switch to compare renderers. DDA_MP_LEGACY_INV=1 keeps the
 * old ImGui approximation instead of the game's real inventory UI. */
static bool mp_legacy_inventory_enabled()
{
    static const bool enabled = []() {
        const char *env = std::getenv( "DDA_MP_LEGACY_INV" );
        return env != nullptr && env[0] != '\0' && std::string( env ) != "0";
    }();
    return enabled;
}

/* DDA MP v4.0a-78: debug switch for default-mode key parity on the client.
 * DDA_MP_KEY_ACTIONS=0 disables it, leaving only the built-in keys. */
static bool mp_key_action_parity()
{
    static const bool enabled = []() {
        const char *env = std::getenv( "DDA_MP_KEY_ACTIONS" );
        return env == nullptr || env[0] == '\0' || std::string( env ) != "0";
    }();
    return enabled;
}

/* DDA MP v4.0a-17: diagnostics for the client inventory bridge. Always
 * compiled, gated by DDA_MP_DIAG at runtime. */
static void mp_inv_log( const std::string &msg )
{
    if( !mp_netplay_diag_on() ) {
        return;
    }
    try {
        std::ofstream f( netplay::mp_diag_dir() + "\\netplay_inventory.log", std::ios::app );
        if( f ) {
            f << msg << "\n";
        }
    } catch( ... ) {
    }
}

static void mp_run_client_throw( const item &thrown, const std::string &uid,
                                 const tripoint_abs_ms &origin );

/* DDA MP v4.1: the client's character mirror. The host serializes the session
 * avatar (raw state: stats, skills, effects, every item), the client
 * deserializes it once per revision and runs the game's own menus on it. The
 * streamed item packets stay only as a fallback and as the row-id map. */
static npc *mp_mirror()
{
    static std::unique_ptr<npc> npc_mirror;
    static std::string src;
    std::string json;
    if( !netplay::client_character_json( json ) || json.empty() ) {
        return npc_mirror.get();
    }
    if( npc_mirror && json == src ) {
        return npc_mirror.get();
    }
    try {
        JsonValue jv = json_loader::from_string( json );
        auto next = std::make_unique<npc>();
        next->deserialize( jv.get_object() );
        npc_mirror = std::move( next );
        src = json;
        int tagged = 0;
        const std::vector<item *> dump = npc_mirror->inv_dump();
        for( const item *it : dump ) {
            if( it != nullptr && !it->get_var( "mp_uid", std::string() ).empty() ) {
                ++tagged;
            }
        }
        mp_inv_log( string_format( "mirror: rebuilt %d bytes, items=%d tagged=%d",
                                   static_cast<int>( json.size() ),
                                   static_cast<int>( dump.size() ), tagged ) );
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "mirror error: " ) + e.what() );
    } catch( ... ) {
        mp_inv_log( "mirror error: unknown" );
    }
    return npc_mirror.get();
}

/* DDA MP v4.0a-27: the client's own @ menu. Running it on the mirror gives
 * Character::disp_info() the real stats/traits/skills and live item list. */
static void mp_run_character_info( const std::string &text )
{
    static const bool mp_info_disabled = []() {
        const char *env = std::getenv( "DDA_MP_NO_INFO_JSON" );
        return env != nullptr && env[0] != '\0' && std::string( env ) != "0";
    }();
    if( mp_info_disabled ) {
        return;
    }
    ( void )text;
    try {
        static const bool mp_look_on = []() {
        const char *v = std::getenv( "DDA_MP_NATIVE_LOOK" );
        return !( v != nullptr && v[0] != '\0' && std::string( v ) == "0" );
    }();
    if( !mp_look_on ) {
        return;
    }
        if( !mp_native_avatar_ready ) {
            return;
        }
        mp_inv_log( "info: opening @ menu on the avatar mirror" );
        // Same layering rule as the inventory: hide the pre-session main menu,
        // keep the @ menu and its own submenus above the blocker.
        ui_adaptor mp_info_blocker( ui_adaptor::disable_uis_below{} );
        get_avatar().disp_info( false );
        mp_inv_log( "info: closed" );
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "info error: " ) + e.what() );
    } catch( ... ) {
        mp_inv_log( "info error: unknown" );
    }
}

/* DDA MP v4.0a-90: the client's own pickup selector. The host streams the ground
 * items around the session avatar (with their tile offsets and whether that
 * avatar can carry them). The client places the real items on a scratch tile of
 * its local map and runs the game's own inventory_multiselector, so the list,
 * categories, counts and denial reasons are the original UI. Only the chosen
 * row indices travel back; the host applies them with the (now character-based)
 * pickup activity. */
namespace
{
class mp_pickup_preset : public inventory_selector_preset
{
    public:
        mp_pickup_preset() {
            // DDA MP v4.0a-257: use the same persisted pickup layout as the
            // host (hierarchy/categories), so the client's menu groups rows and
            // sizes itself like the host's instead of a flat default list.
            save_state = &pickup_ui_default_state;
        }
        std::string get_denial( const item_location &loc ) const override {
            if( loc && loc->get_var( "mp_can_take", std::string( "1" ) ) == "0" ) {
                return _( "You can't carry that." );
            }
            return std::string();
        }
};

/* DDA MP v4.0a-105: the pickup rows act on the client's own keybindings, the
 * same way the host's pickup does: ENTER takes the row, the "Wield" action key
 * puts it in hand and the "Wear" action key puts it on. The keys come from the
 * game's keybinding table, so a rebind on the client is honoured. Only the row
 * indices travel to the host, which applies them with its own pickup code. */
class mp_pickup_selector : public inventory_multiselector
{
    public:
        explicit mp_pickup_selector( Character &u, const inventory_selector_preset &preset ) :
            inventory_multiselector( u, preset, _( "ITEMS TO PICK UP" ), {},
                                     /*allow_select_contained=*/true ) {
            // DDA MP v4.0a-236: same actions and hint line as the host's
            // pickup_selector, so the client's menu explains the same keys.
            ctxt.register_action( "WEAR" );
            ctxt.register_action( "WIELD" );
            set_hint( string_format(
                          _( "<color_yellow>%s</color> Wield  <color_yellow>%s</color> Wear  <color_yellow>%s</color> Expand  <color_yellow>%s</color> All  <color_yellow>%s</color> Examine\n"
                             "Quantity: <color_yellow>%s</color> to mark selected  <color_yellow>%s</color>/<color_yellow>%s</color> to offset  type number then <color_yellow>%s</color> to set" ),
                          ctxt.get_desc( "WIELD" ),
                          ctxt.get_desc( "WEAR" ),
                          ctxt.get_desc( "SHOW_HIDE_CONTENTS" ),
                          ctxt.get_desc( "SHOW_HIDE_CONTENTS_ALL" ),
                          ctxt.get_desc( "EXAMINE" ),
                          ctxt.get_desc( "MARK_WITH_COUNT" ),
                          ctxt.get_desc( "INCREASE_COUNT" ),
                          ctxt.get_desc( "DECREASE_COUNT" ),
                          ctxt.get_desc( "TOGGLE_ENTRY" ) ) );
        }

        /// 0 = take, 1 = wield, 2 = wear; meaningful when nodes is non-empty.
        int equip = 0;
        /// Row indices the host should act on; empty when the menu was closed.
        std::vector<int> nodes;
        /// Selected quantity per row, aligned with `nodes`.
        std::vector<int> counts;

        /// Rows marked with SPACE, falling back to the highlighted row.
        std::vector<int> chosen_nodes() {
            std::vector<int> out;
            counts.clear();
            for( const std::pair<item_location, int> &drop : to_use ) {
                const std::string nv = drop.first->get_var( "mp_node", std::string() );
                if( !nv.empty() ) {
                    out.push_back( std::atoi( nv.c_str() ) );
                    counts.push_back( std::max( 1, drop.second ) );
                }
            }
            if( out.empty() ) {
                const inventory_entry &hl = get_highlighted();
                if( hl.is_item() ) {
                    const std::string nv = hl.any_item()->get_var( "mp_node", std::string() );
                    if( !nv.empty() ) {
                        out.push_back( std::atoi( nv.c_str() ) );
                        counts.push_back( static_cast<int>(
                                              std::max<std::size_t>( 1, hl.get_available_count() ) ) );
                    }
                }
            }
            if( counts.size() != out.size() ) {
                counts.assign( out.size(), 1 );
            }
            return out;
        }
};

/// First key bound to a default-mode action, so the client's rebinds apply.
int mp_action_hotkey( action_id act, int fallback )
{
    const std::optional<input_event> ev = hotkey_for_action( act, 1, false );
    return ev ? ev->get_first_input() : fallback;
}
} // namespace

static void mp_run_pickup( const std::string &text )
{
    try {
        const netplay::inv_packet pkt = netplay::parse_inv_packet( text );
        if( pkt.entries.empty() ) {
            return;
        }
        // DDA MP v4.0a-309 test hook: choose the last streamed row and send its
        // stable uid without opening the selector.
        if( const char *auto_pick = std::getenv( "DDA_MP_TEST_PICKUP_AUTO" );
            auto_pick != nullptr && auto_pick[0] != '\0' ) {
            // DDA MP v4.0a-362: targeted cargo/quantity test. A type filter
            // selects the row (cargo rows are appended after ground rows), and
            // an optional count exercises the uid:count pickup wire form.
            const char *want_type = std::getenv( "DDA_MP_TEST_PICKUP_TYPE" );
            int choose = -1;
            if( want_type != nullptr && want_type[0] != '\0' ) {
                for( int i = static_cast<int>( pkt.entries.size() ) - 1; i >= 0; --i ) {
                    if( pkt.entries[i].id == want_type ) {
                        choose = i;
                        break;
                    }
                }
            } else {
                // Prefer the damaged twin so the test proves uid addressing,
                // not just "first item of this type".
                for( int i = 0; i < static_cast<int>( pkt.entries.size() ); ++i ) {
                    if( pkt.entries[i].damage > 0 ) {
                        choose = i;
                        break;
                    }
                }
                if( choose < 0 ) {
                    choose = static_cast<int>( pkt.entries.size() ) - 1;
                }
            }
            if( choose >= 0 && !pkt.entries[choose].uid.empty() ) {
                const char *want_count_env = std::getenv( "DDA_MP_TEST_PICKUP_COUNT" );
                const int want_count = want_count_env != nullptr ?
                                       std::max( 1, std::atoi( want_count_env ) ) : 1;
                std::string uid = pkt.entries[choose].uid;
                if( want_count > 1 ) {
                    uid += ":" + std::to_string( want_count );
                }
                netplay::client_send_pickup_action(
                    pkt.header.generation, { choose }, 0, { uid } );
                mp_inv_log( string_format(
                                "pickup: auto uid row=%d uid=%s dmg=%d type=%s count=%d avail=%d",
                                choose, pkt.entries[choose].uid.c_str(),
                                pkt.entries[choose].damage, pkt.entries[choose].id.c_str(),
                                want_count, pkt.entries[choose].charges ) );
            }
            return;
        }
        // DDA MP v4.0a-236: the host's pickup lists the streamed ground rows
        // as MAP items (one category, flat list). The old client copy stacked
        // them into a synthetic backpack, which made the selector print a
        // container hierarchy and per-item category headers the host does not
        // show. Put the display copies on a temporary scratch tile instead and
        // restore it when the menu closes.
        map &here = get_map();
        // The selector's Character is the mirror avatar, so the header stats
        // (volume/weight) are the character's own, like the host's pickup.
        avatar &viewer = get_avatar();
        const tripoint_bub_ms scratch( 2, 2, 0 );
        struct mp_scratch_guard {
            map &m;
            tripoint_bub_ms p;
            ter_id ter;
            furn_id furn;
            ~mp_scratch_guard() {
                m.i_clear( p );
                m.ter_set( p, ter );
                m.furn_set( p, furn );
            }
        } scratch_guard{ here, scratch, here.ter( scratch ), here.furn( scratch ) };
        static const ter_id t_floor( "t_floor" );
        static const furn_id f_null( "f_null" );
        here.ter_set( scratch, t_floor );
        here.furn_set( scratch, f_null );
        here.i_clear( scratch );
        int added = 0;
        for( size_t i = 0; i < pkt.entries.size(); i++ ) {
            const netplay::inv_entry_view &e = pkt.entries[i];
            if( !item::type_is_defined( itype_id( e.id ) ) ) {
                continue;
            }
            item it( itype_id( e.id ), calendar::turn );
            if( !e.item_json.empty() ) {
                try {
                    JsonValue jv = json_loader::from_string( e.item_json );
                    it.deserialize( jv.get_object() );
                } catch( ... ) {
                    // Malformed row: keep the flat fallback below.
                }
            }
            it.set_var( "mp_node", std::to_string( i ) );
            it.set_var( "mp_can_take", e.can_take ? "1" : "0" );
            if( e.item_json.empty() ) {
                if( e.charges > 0 &&
                    ( it.count_by_charges() || it.is_magazine() || it.is_ammo() || it.is_tool() ) ) {
                    it.charges = e.charges;
                }
                if( e.damage > 0 ) {
                    it.set_damage( e.damage );
                }
                if( e.filthy ) {
                    it.set_flag( flag_FILTHY );
                }
            }
            it.is_favorite = e.favorite;
            here.add_item_or_charges( scratch, it, false );
            ++added;
        }
        if( added == 0 ) {
            return;
        }
        int equip = 0;
        std::vector<int> nodes;
        std::vector<int> counts;
        {
            ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
            mp_pickup_preset preset;
            mp_pickup_selector sel( viewer, preset );
            sel.set_title( _( "Pickup" ) );
            sel.clear_items();
            sel.add_map_items( scratch );
            const int wield_key = mp_action_hotkey( ACTION_WIELD, 'w' );
            const int wear_key = mp_action_hotkey( ACTION_WEAR, 'W' );
            sel.row_action_handler = [&sel, wield_key, wear_key]( const std::string & action,
            const input_event & raw ) {
                int kind = -1;
                if( action == "CONFIRM" ) {
                    kind = 0;
                } else if( raw.get_first_input() > 0 && raw.get_first_input() == wield_key ) {
                    kind = 1;
                } else if( raw.get_first_input() > 0 && raw.get_first_input() == wear_key ) {
                    kind = 2;
                } else {
                    return false;
                }
                std::vector<int> chosen = sel.chosen_nodes();
                if( chosen.empty() ) {
                    return false;
                }
                sel.nodes = std::move( chosen );
                sel.equip = kind;
                return true;
            };
            sel.execute();
            nodes = sel.nodes;
            equip = sel.equip;
            counts = sel.counts;
        }
        // DDA MP v4.0a-307: address the exact host items by their stable uid;
        // fall back to node indices if a row has no uid.
        std::vector<std::string> uids;
        bool all_uids = !nodes.empty();
        for( std::size_t i = 0; i < nodes.size(); ++i ) {
            const int node = nodes[i];
            if( node < 0 || node >= static_cast<int>( pkt.entries.size() ) ||
                pkt.entries[node].uid.empty() ) {
                all_uids = false;
                break;
            }
            const int count = i < counts.size() ? std::max( 1, counts[i] ) : 1;
            uids.push_back( pkt.entries[node].uid + ":" + std::to_string( count ) );
        }
        if( !all_uids ) {
            uids.clear();
        }
        mp_inv_log( string_format( "pickup: rows=%d chosen=%d uids=%d equip=%d",
                                   static_cast<int>( pkt.entries.size() ),
                                   static_cast<int>( nodes.size() ),
                                   static_cast<int>( uids.size() ), equip ) );
        if( !nodes.empty() ) {
            netplay::client_send_pickup_action( pkt.header.generation, nodes, equip, uids );
        }
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "pickup error: " ) + e.what() );
    } catch( ... ) {
        mp_inv_log( "pickup error: unknown" );
    }
}

/* DDA MP v4.0a-17: exact host inventory on the client.
 *
 * The client keeps a real Character mirror of its avatar (raw JSON from the
 * host). The game's own inventory_pick_selector runs on that mirror, so the
 * list, categories, counts, invlets and item info are the original UI over the
 * original item objects. Each mirror item is tagged with the host row index
 * through its stable mp_uid, so an action names the very same host item even
 * if the mirror rebuilt the inventory in a different order. The streamed rows
 * remain only as a fallback when no mirror snapshot is available. */
/* DDA MP v4.0a-159: start client-side throw targeting for the chosen item.
 * Shared by the inventory item menu and the 't' throw-item selection, so both
 * paths pick a throwable and enter the same reticle. */
static void mp_start_client_throw( const item &it, const std::string &uid )
{
    static const bool mp_legacy_throw = []() {
        const char *env = std::getenv( "DDA_MP_LEGACY_THROW" );
        return env != nullptr && env[0] != '\0' && std::string( env ) != "0";
    }();
    // Running the stock target_ui against the client's local map needs a fully
    // initialised client game/map; it is opt-in until the client has a real map
    // view (otherwise it can hard-crash).
    static const bool mp_try_host_aim = []() {
        const char *env = std::getenv( "DDA_MP_TRY_HOST_AIM" );
        return env != nullptr && env[0] != '\0' && std::string( env ) != "0";
    }();
    if( !mp_legacy_throw && mp_try_host_aim && mp_have_origin ) {
        mp_run_client_throw( it, uid,
                             tripoint_abs_ms( mp_origin_x, mp_origin_y, mp_origin_z ) );
        return;
    }
    avatar &viewer = get_avatar();
    mp_throw_uid = uid;
    mp_throw_dx = 1;
    mp_throw_dy = 0;
    mp_throw_name = it.tname();
    mp_throw_range = std::max( 1, viewer.throw_range( it ) );
    const std::string tr_var = it.get_var( "mp_throw_range", std::string() );
    if( !tr_var.empty() ) {
        mp_throw_range = std::max( 1, std::atoi( tr_var.c_str() ) );
    }
    mp_throw_active = true;
    // Same idea as target_ui::choose_initial_target: start on the nearest
    // visible target in range instead of an arbitrary tile.
    {
        auto glyph_at = []( int dx, int dy ) -> uint32_t {
            if( mp_aim_w <= 0 || mp_aim_h <= 0 ) {
                return 0;
            }
            const int x = mp_aim_w / 2 + dx;
            const int y = mp_aim_h / 2 + dy;
            if( x < 0 || y < 0 || x >= mp_aim_w || y >= mp_aim_h ) {
                return 0;
            }
            const size_t i = static_cast<size_t>( y ) * mp_aim_w + x;
            return i < mp_aim_glyphs.size() ? mp_aim_glyphs[i] : 0;
        };
        int best = INT_MAX;
        for( const netplay::aim_target &t : mp_aim_targets ) {
            // AIM_TARGETS offsets can be one tile off from the glyph cells;
            // snap to the character glyph when present.
            int tx = t.dx;
            int ty = t.dy;
            if( t.is_character && glyph_at( tx, ty ) != '@' ) {
                static const int offs[8][2] = {
                    { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 },
                    { -1, -1 }, { -1, 1 }, { 1, -1 }, { 1, 1 }
                };
                for( const auto &o : offs ) {
                    if( glyph_at( t.dx + o[0], t.dy + o[1] ) == '@' ) {
                        tx = t.dx + o[0];
                        ty = t.dy + o[1];
                        break;
                    }
                }
            }
            const int d = std::abs( tx ) + std::abs( ty );
            if( d > 0 && d <= mp_throw_range && d < best ) {
                best = d;
                mp_throw_dx = tx;
                mp_throw_dy = ty;
            }
        }
    }
    mp_aim_text.clear();
    mp_client_aim_lines.clear();
    mp_aim_char.reset();
    if( !mp_char_json_cache.empty() ) {
        try {
            JsonValue jv = json_loader::from_string( mp_char_json_cache );
            std::unique_ptr<npc> tmp = std::make_unique<npc>();
            tmp->deserialize( jv.get_object() );
            mp_aim_char = std::move( tmp );
            mp_aim_item = it;
        } catch( ... ) {
            mp_aim_char.reset();
        }
    }
}

bool client_item_menu_action( const item_location &loc, int action )
{
    // DDA MP v4.0a-338: game::inventory_item_menu now runs natively on the
    // client mirror. Host-authoritative actions are forwarded by the item's
    // stable mp_uid; purely local views (open container, recipe, auto pickup)
    // are left to the native code.
    if( !loc ) {
        return false;
    }
    const std::string uid = loc->get_var( "mp_uid", std::string() );
    if( uid.empty() ) {
        return false;
    }
    item_location mloc = loc;
    switch( action ) {
        case 'a':
        case 'R':
        case 'E':
        case 'W':
        case 'w':
        case 'c':
        case 'T':
        case 'd':
        case 'U':
        case 'r':
        case 'p':
        case 'm':
        case 'D':
        case 'f':
            netplay::client_send_inventory_uid( uid, action );
            mp_inv_log( string_format( "action: native uid key=%c", static_cast<char>( action ) ) );
            return true;
        case 't':
            mp_start_client_throw( *loc, uid );
            return true;
        case 'g':
            netplay::client_send_inventory_uid( uid, 'g' );
            mp_inv_log( "action: native uid key=g give" );
            return true;
        case 'i':
            if( loc->is_container() ) {
                // Same selector chain as game_menus::inv::insert_items, but
                // the resulting source uids travel to the host.
                avatar &viewer = get_avatar();
                inventory_holster_preset holster_preset( mloc, &viewer );
                inventory_insert_selector insert_menu( viewer, holster_preset,
                                                       _( "ITEMS TO INSERT" ), false );
                insert_menu.add_character_items( viewer );
                insert_menu.set_display_stats( true );
                insert_menu.set_title( string_format( _( "Put item into %s" ), loc->tname() ) );
                insert_menu.set_hint( string_format(
                                          _( "Choose an item to put into your %s" ),
                                          loc->tname( 1, false ) ) );
                const drop_locations picked = insert_menu.execute();
                std::vector<std::string> insert_uids;
                for( const drop_location &dl : picked ) {
                    const std::string src_uid = dl.first->get_var( "mp_uid", std::string() );
                    if( !src_uid.empty() ) {
                        insert_uids.push_back( src_uid );
                    }
                }
                if( !insert_uids.empty() ) {
                    netplay::client_send_inventory_uid( uid, 'i', insert_uids );
                }
                mp_inv_log( string_format( "action: native uid key=i targets=%d",
                                           static_cast<int>( insert_uids.size() ) ) );
            }
            return true;
        case 'v':
            if( loc->is_container() ) {
                mloc.favorite_settings_menu();
                std::ostringstream os;
                JsonOut js( os );
                js.start_array();
                for( item_pocket *pocket : mloc->get_pockets(
                []( const item_pocket & ) {
                return true;
                } ) ) {
                    pocket->settings.serialize( js );
                }
                js.end_array();
                netplay::client_send_inventory_settings_uid( uid, os.str() );
                mp_inv_log( "action: native uid key=v settings" );
            }
            return true;
        case '=': {
            const int invlet = popup_getkey(
                                   _( "Enter new letter.  Press SPACE to clear a manually-assigned letter, ESCAPE to cancel." ) );
            if( invlet != KEY_ESCAPE && ( invlet == ' ' || inv_chars.valid( invlet ) ) ) {
                netplay::client_send_inventory_uid( uid, '=', {}, { invlet } );
            }
            return true;
        }
        case '<':
        case '>':
            for( item_pocket *pocket : mloc->get_standard_pockets() ) {
                pocket->settings.set_collapse( action == '>' );
            }
            {
                std::ostringstream os;
                JsonOut js( os );
                js.start_array();
                for( item_pocket *pocket : mloc->get_pockets(
                []( const item_pocket & ) {
                return true;
                } ) ) {
                    pocket->settings.serialize( js );
                }
                js.end_array();
                netplay::client_send_inventory_settings_uid( uid, os.str() );
            }
            mp_inv_log( string_format( "action: native uid key=%c collapse",
                                       static_cast<char>( action ) ) );
            return true;
        default:
            // 'o' (open container), 'V' (recipe) and +/- auto pickup stay
            // local to the native menu.
            return false;
    }
}

static void mp_run_host_inventory( const std::string &text )
{
    try {
    // Block only the UI that existed before the session (the main menu we
    // joined from). Created before the inventory windows, so every session
    // window and popup draws above it while pre-session UI stays hidden.
    ui_adaptor mp_session_blocker( ui_adaptor::disable_uis_below{} );
    // DDA MP v4.1: the inventory exists only on the mirror. No rows are
    // rebuilt here any more; if the snapshot has not arrived yet the menu
    // waits for it instead of showing a synthetic copy.
    (void)text;
    static const bool mp_look_on = []() {
        const char *v = std::getenv( "DDA_MP_NATIVE_LOOK" );
        return !( v != nullptr && v[0] != '\0' && std::string( v ) == "0" );
    }();
    if( !mp_look_on ) {
        return;
    }
    if( !mp_native_avatar_ready ) {
        mp_inv_log( "inventory: no character mirror yet" );
        return;
    }
    avatar &viewer = get_avatar();
    // Same preset/state as game_menus::inv::common, so the client's category
    // view/sort mode matches the host's inventory instead of a fresh default.
    inventory_selector_preset inv_preset = default_preset;
    inv_preset.save_state = &inventory_ui_default_state;
    inventory_pick_selector sel( viewer, inv_preset );
    sel.set_title( _( "Inventory" ) );
    int assigned = 0;
    for( const item *it : viewer.inv_dump() ) {
        if( it != nullptr && it->invlet != '\0' ) {
            ++assigned;
        }
    }
    // Exact host string (with colour tags) so the client's own translation
    // is used instead of falling back to English.
    sel.set_hint( string_format(
                      _( "Item hotkeys assigned: <color_light_gray>%d</color>/<color_light_gray>%d</color>" ),
                      assigned, static_cast<int>( inv_chars.size() ) ) );
    sel.show_invlet( true );
    sel.drag_enabled = true;
    // The selector constructor does not populate itself; the host's menu does
    // this explicitly before every pass (see game_menus::inv::common).
    sel.clear_items();
    sel.add_character_items( viewer );
    mp_inv_log( string_format( "built: top=%d worn=%d armed=%d",
                               static_cast<int>( viewer.inv_dump().size() ),
                               static_cast<int>( viewer.worn.size() ),
                               viewer.is_armed() ? 1 : 0 ) );
    // Same flow as game_menus::inv::common: pick an item, show its action
    // menu, and when "open" is chosen dive into the container and repeat.
    std::vector<item_location> open_stack;
    while( true ) {
        item_location chosen;
        if( open_stack.empty() ) {
            sel.clear_items();
            sel.add_character_items( viewer );
            chosen = sel.execute();
        } else {
            item_location &container = open_stack.back();
            container_inventory_selector cs( viewer, container );
            cs.set_title( string_format( _( "Inventory of %s" ), container->tname() ) );
            cs.set_hint( string_format(
                             _( "Item hotkeys assigned: <color_light_gray>%d</color>/<color_light_gray>%d</color>" ),
                             assigned, static_cast<int>( inv_chars.size() ) ) );
            cs.clear_items();
            cs.add_contained_items( container );
            chosen = cs.execute();
            if( !chosen ) {
                open_stack.pop_back();
                continue;
            }
        }
        if( !chosen ) {
            break;
        }
        // DDA MP v4.0a-338: the real game menu on the mirror item. Host
        // actions are routed by client_item_menu_action() through the item's
        // mp_uid; container browsing and recipe view stay native/local.
        g->inventory_item_menu( chosen );
        continue;
    }
    mp_inv_log( "closed" );
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "error: " ) + e.what() );
    } catch( ... ) {
        mp_inv_log( "error: unknown" );
    }
}

/* DDA MP v4.0a-235: the host's "Wield what?" / "Wear what?" menus. The client
 * runs the same inventory selector on its mirror and sends only the chosen
 * item's command, instead of opening the whole inventory with its row menu. */
static void mp_run_equip_select( int key, const std::string &title,
                                 const std::string &hint )
{
    try {
        ui_adaptor mp_session_blocker( ui_adaptor::disable_uis_below{} );
        if( !mp_native_avatar_ready ) {
            mp_inv_log( "equip: no character mirror yet" );
            return;
        }
        avatar &viewer = get_avatar();
        inventory_selector_preset inv_preset;
        inventory_pick_selector sel( viewer, inv_preset );
        sel.set_title( title );
        sel.set_hint( hint );
        sel.set_display_stats( false );
        sel.clear_items();
        sel.add_character_items( viewer );
        if( sel.empty() ) {
            popup( _( "You have nothing suitable." ) );
            return;
        }
        item_location chosen = sel.execute();
        if( !chosen ) {
            return;
        }
        const std::string uid = chosen->get_var( "mp_uid", std::string() );
        if( uid.empty() ) {
            mp_inv_log( "equip: item has no mp_uid, ignored" );
            return;
        }
        netplay::client_send_inventory_uid( uid, key );
        mp_inv_log( string_format( "equip: uid key=%c", static_cast<char>( key ) ) );
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "equip error: " ) + e.what() );
    } catch( ... ) {
        mp_inv_log( "equip error: unknown" );
    }
}

/* DDA MP v4.0a-159: 't' opens the throw-item selection (like the host's
 * avatar_action::plthrow -> game_menus::inv::titled_menu( "Throw item" )),
 * not the general inventory. Picking an item starts the throw reticle. */
static void mp_run_throw_select( const std::string &text )
{
    try {
        ui_adaptor mp_session_blocker( ui_adaptor::disable_uis_below{} );
        (void)text;
        if( !mp_native_avatar_ready ) {
            mp_inv_log( "throw: no character mirror yet" );
            return;
        }
        avatar &viewer = get_avatar();
        inventory_selector_preset inv_preset;
        inventory_pick_selector sel( viewer, inv_preset );
        sel.set_title( _( "Throw item" ) );
        sel.set_display_stats( false );
        sel.clear_items();
        sel.add_character_items( viewer );
        if( sel.empty() ) {
            popup( _( "You don't have any items to throw." ) );
            return;
        }
        item_location chosen = sel.execute();
        if( !chosen ) {
            return;
        }
        const item &it = *chosen;
        const std::string uid = it.get_var( "mp_uid", std::string() );
        if( uid.empty() ) {
            mp_inv_log( "throw: item has no mp_uid, ignored" );
            return;
        }
        mp_start_client_throw( it, uid );
        mp_inv_log( "throw: selected" );
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "throw error: " ) + e.what() );
    } catch( ... ) {
        mp_inv_log( "throw error: unknown" );
    }
}

/* DDA MP v4.0a-39: the host's real aiming UI on the client.
 *
 * target_ui is now Character-based. The client's local avatar is temporarily
 * moved to the streamed world origin (the session avatar's position) and the
 * bubble is re-anchored, so g->draw/mode_throw show the host terrain and the
 * stock reticle. Only the chosen offset is sent to the host. */
/* DDA MP v4.0a-45: host-style aiming panel, drawn after the canvas. The host
 * text carries <color_x> tags; they are parsed here instead of showing tags. */
/* DDA MP v4.0a-46: the host renders its real w_target aiming window and
 * streams the cells; the client simply paints that grid, so layout, colours,
 * target info, steadiness bar and chances match cell for cell. */
static netplay::sidebar_frame mp_aim_panel;
static bool mp_have_aim_panel = false;
static std::vector<netplay::sidebar_cell> mp_aim_title_cells;

static void mp_build_client_aim_panel();
static void mp_client_aim_recalc()
{
    mp_client_aim_lines.clear();
    if( !mp_aim_char || mp_aim_w <= 0 || mp_aim_h <= 0 ) {
        return;
    }
    const int tx = mp_aim_w / 2 + mp_throw_dx - mp_aim_view_dx;
    const int ty = mp_aim_h / 2 + mp_throw_dy - mp_aim_view_dy;
    if( tx < 0 || ty < 0 || tx >= mp_aim_w || ty >= mp_aim_h ) {
        return;
    }
    const size_t idx = static_cast<size_t>( ty ) * mp_aim_w + tx;
    const std::string critter = idx < mp_aim_critters.size() ? mp_aim_critters[idx] : "";
    const bool on_char_glyph = idx < mp_aim_glyphs.size() && mp_aim_glyphs[idx] == '@';
    const bool is_character = on_char_glyph ||
                              critter.rfind( "npc_", 0 ) == 0 ||
                              critter.rfind( "player_", 0 ) == 0;
    const int light = idx < mp_aim_light.size() ? mp_aim_light[idx] : 0;
    const bool sees = ( idx < mp_aim_flags.size() && ( mp_aim_flags[idx] & 32 ) != 0 ) ||
                      light > 0;
    const double range = std::sqrt( static_cast<double>( mp_throw_dx * mp_throw_dx +
                                   mp_throw_dy * mp_throw_dy ) );
    // DDA MP v4.0a-75: the exact dodge of a character target, so the client's
    // dispersion matches the host's own aiming panel.
    double target_dodge = 0.0;
    if( is_character ) {
        for( const netplay::aim_target &t : mp_aim_targets ) {
            if( t.dx == mp_throw_dx && t.dy == mp_throw_dy && t.is_character ) {
                target_dodge = t.dodge;
                break;
            }
        }
    }
    mp_client_aim_lines = target_handler::netplay_throw_aim_client(
                              *mp_aim_char, mp_aim_item, critter, is_character, range,
                              mp_throw_range, light * 50.0f, sees, target_dodge );
    mp_build_client_aim_panel();
}

static void mp_build_client_aim_panel()
{
    // DDA MP v4.0a-80: clamp to the real terminal; a window narrower than the
    // host's 55 columns used to place the offscreen window at a negative x,
    // and a short terminal printed the hotkey hints above row 0.
    const int wwid = std::min( 55, TERMX );
    const int whei = std::min( 33, TERMY );
    if( wwid < 20 || whei < 10 ) {
        return;
    }
    catacurses::window w = catacurses::newwin( whei, wwid, point( TERMX - wwid, 0 ) );
    if( !w ) {
        return;
    }
    werase( w );
    draw_border( w );
    mvwprintz( w, point( 2, 0 ), c_white, "< " );
    trim_and_print( w, point( 4, 0 ), wwid - 7, c_red,
                    string_format( _( "Throwing %s" ), mp_throw_name ) );
    wprintz( w, c_white, " >" );

    // Target name: minimap beacons cover the host and creatures whose cell id
    // is not in the snapshot; otherwise fall back to the critter type.
    std::string target_name;
    std::string target_id;
    bool on_character_glyph = false;
    if( mp_aim_w > 0 && mp_aim_h > 0 ) {
        const int gx = mp_aim_w / 2 + mp_throw_dx;
        const int gy = mp_aim_h / 2 + mp_throw_dy;
        if( gx >= 0 && gy >= 0 && gx < mp_aim_w && gy < mp_aim_h ) {
            const size_t gidx = static_cast<size_t>( gy ) * mp_aim_w + gx;
            on_character_glyph = gidx < mp_aim_glyphs.size() && mp_aim_glyphs[gidx] == '@';
        }
    }
    const netplay::aim_target *target_char = nullptr;
    for( const netplay::aim_target &t : mp_aim_targets ) {
        if( t.dx == mp_throw_dx && t.dy == mp_throw_dy ) {
            // Character rows are only valid when the cursor cell really holds
            // the character glyph; otherwise a neighbouring tile would show
            // the target as if it stood there.
            if( !t.is_character || on_character_glyph ) {
                target_name = t.name;
                if( t.is_character ) {
                    target_char = &t;
                }
            }
            break;
        }
    }
    if( mp_aim_w > 0 && mp_aim_h > 0 ) {
        const int tx = mp_aim_w / 2 + mp_throw_dx;
        const int ty = mp_aim_h / 2 + mp_throw_dy;
        if( tx >= 0 && ty >= 0 && tx < mp_aim_w && ty < mp_aim_h ) {
            const size_t idx = static_cast<size_t>( ty ) * mp_aim_w + tx;
            if( idx < mp_aim_critters.size() && !mp_aim_critters[idx].empty() ) {
                target_id = mp_aim_critters[idx];
                if( target_name.empty() &&
                    mtype_id( target_id ).is_valid() ) {
                    target_name = mtype_id( target_id ).obj().nname();
                }
            }
        }
    }

    nc_color col = c_light_gray;
    int ty = 1;
    const double dist = std::sqrt( static_cast<double>( mp_throw_dx * mp_throw_dx +
                                   mp_throw_dy * mp_throw_dy ) );
    // If the cursor is on a character glyph but the target list offset is one
    // tile off, resolve the nearest character target.
    if( target_char == nullptr && mp_aim_w > 0 && mp_aim_h > 0 ) {
        const int cx = mp_aim_w / 2 + mp_throw_dx;
        const int cy = mp_aim_h / 2 + mp_throw_dy;
        if( cx >= 0 && cy >= 0 && cx < mp_aim_w && cy < mp_aim_h ) {
            const size_t cidx = static_cast<size_t>( cy ) * mp_aim_w + cx;
            if( cidx < mp_aim_glyphs.size() && mp_aim_glyphs[cidx] == '@' ) {
                int best = 2;
                for( const netplay::aim_target &t : mp_aim_targets ) {
                    if( !t.is_character ) {
                        continue;
                    }
                    const int d = std::abs( t.dx - mp_throw_dx ) +
                                  std::abs( t.dy - mp_throw_dy );
                    if( d < best ) {
                        best = d;
                        target_char = &t;
                        target_name = t.name;
                    }
                }
            }
        }
    }
    int targets_in_range = 0;
    for( const netplay::aim_target &t : mp_aim_targets ) {
        if( t.dx * t.dx + t.dy * t.dy <= mp_throw_range * mp_throw_range ) {
            ++targets_in_range;
        }
    }
    print_colored_text( w, point( 1, ty++ ), col, col,
                        string_format( "<color_light_gray>%s  %s  %s</color>",
                                       string_format( _( "Range: %d/%d" ),
                                               static_cast<int>( dist ), mp_throw_range ),
                                       string_format( _( "Elevation: %d" ), 0 ),
                                       string_format( _( "Targets: %d" ), targets_in_range ) ) );
    ++ty; // blank line after the cursor stats, as in target_ui
    if( target_char != nullptr ) {
        // Raw NPC facts from the AIM_TARGETS packet, laid out like npc::print_info.
        mvwprintz( w, point( 1, ty++ ), c_light_blue, _( "-----CHARACTER-----" ) );
        const std::pair<std::string, nc_color> bar = get_hp_bar( target_char->hp_pct, 100 );
        mvwprintz( w, point( 1, ty ), bar.second, bar.first );
        mvwhline( w, point( 4, ty ), c_white, '.',
                  std::max( 0, 5 - utf8_width( bar.first ) ) );
        trim_and_print( w, point( 7, ty ), wwid - 9,
                        decode_cell_color( target_char->name_color ),
                        target_char->name );
        ++ty;
        const auto att = Creature::get_attitude_ui_data(
                             static_cast<Creature::Attitude>( target_char->attitude ) );
        mvwprintz( w, point( 1, ty ), att.second, "%s", att.first.translated() );
        wprintz( w, c_light_gray, ";" );
        wprintz( w, decode_cell_color( target_char->name_color ), " %s",
                 npc_attitude_name( static_cast<npc_attitude>( target_char->npc_attitude ) ) );
        ++ty;
        const bool sees_you = target_char->sees_you != 0;
        print_colored_text( w, point( 1, ty++ ), col, col,
                            string_format( "<color_%s>%s</color>",
                                           sees_you ? "yellow" : "green",
                                           sees_you ? _( "Aware of your presence" ) :
                                           _( "Unaware of you" ) ) );
        if( !target_char->wielded.empty() ) {
            print_colored_text( w, point( 1, ty++ ), col, col,
                                std::string( "<color_light_gray>" ) + _( "Wielding: " ) +
                                std::string( "</color><color_red>" ) + target_char->wielded +
                                std::string( "</color>" ) );
        }
    } else if( !target_id.empty() && mp_aim_char && mtype_id( target_id ).is_valid() ) {
        monster tmp( mtype_id( target_id ), mp_aim_char->pos_bub() );
        ty = tmp.print_info( w, ty, 6, 1 );
    } else if( !target_name.empty() && ty < whei - 4 ) {
        print_colored_text( w, point( 1, ty++ ), col, col,
                            string_format( "<color_white>%s %s</color>",
                                           _( "Target:" ), target_name ) );
    }
    ty += 2; // two blank lines between the character block and steadiness
    for( size_t li = 1; li < mp_client_aim_lines.size(); li++ ) {
        if( ty >= whei - 6 ) {
            break;
        }
        ty += fold_and_print( w, point( 1, ty ), wwid - 2, col, mp_client_aim_lines[li] );
    }
    mvwprintz( w, point( 1, whei - 5 ), c_white,
               _( "Move cursor with directional keys" ) );
    mvwprintz( w, point( 1, whei - 4 ), c_white,
               "%s %s", _( "Mouse: LMB: Target, Wheel: Cycle," ), _( "RMB: Fire" ) );
    mvwprintz( w, point( 1, whei - 3 ), c_white,
               "%s %s", string_format( _( "[%s] Cycle targets;" ), "TAB" ),
               string_format( _( "[%s] %s." ), "f",
                              to_translation( "[Hotkey] to throw", "to throw" ).translated() ) );
    mvwprintz( w, point( 1, whei - 2 ), c_white,
               string_format( _( "[%s] target self; [%s] toggle snap-to-target" ),
                              "0", "*" ) );

    // Send only the interior; the client paints its own border (ACS glyphs
    // are not in the client font).
    mp_aim_panel.width = wwid - 2;
    mp_aim_panel.height = whei - 2; // interior only; title goes on the border
    mp_aim_panel.cells.assign(
        static_cast<size_t>( mp_aim_panel.width ) * mp_aim_panel.height, {} );
    cata_cursesport::WINDOW *wraw = w.get<cata_cursesport::WINDOW>();
    mp_aim_title_cells.assign( static_cast<size_t>( mp_aim_panel.width ), {} );
    for( int x = 0; x < wwid - 2; x++ ) {
        const cata_cursesport::cursecell &raw = wraw->line[0].chars[x + 1];
        mp_aim_title_cells[static_cast<size_t>( x )].text = raw.ch;
        mp_aim_title_cells[static_cast<size_t>( x )].color = static_cast<int>( raw.FG );
        mp_aim_title_cells[static_cast<size_t>( x )].bg = static_cast<int>( raw.BG );
    }
    for( int y = 0; y < whei - 2; y++ ) {
        for( int x = 0; x < wwid - 2; x++ ) {
            const cata_cursesport::cursecell &raw = wraw->line[y + 1].chars[x + 1];
            netplay::sidebar_cell &c = mp_aim_panel.cells[
                                           static_cast<size_t>( y ) * mp_aim_panel.width + x];
            c.text = raw.ch;
            c.color = static_cast<int>( raw.FG );
            c.bg = static_cast<int>( raw.BG );
        }
    }
    mp_have_aim_panel = true;
}


static void mp_draw_aim_panel()
{
    if( !mp_have_aim_panel || mp_aim_panel.width <= 0 || mp_aim_panel.height <= 0 ) {
        return;
    }
    const ImGuiIO &io = ImGui::GetIO();
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    const float cw = ImGui::CalcTextSize( "M" ).x;
    const float ch = ImGui::GetTextLineHeight();
    const float pw = ( mp_aim_panel.width + 2 ) * cw;
    const float ph = ( mp_aim_panel.height + 2 ) * ch;
    const float px = std::max( 4.0f, io.DisplaySize.x - pw - 4.0f );
    const float py = 0.0f;
    dl->AddRectFilled( ImVec2( px - cw * 0.5f, py - ch * 0.5f ),
                       ImVec2( px + pw + cw * 0.5f, py + ph + ch * 0.5f ),
                       IM_COL32( 0, 0, 0, 255 ) );
    auto is_box_glyph = []( const std::string & s ) {
        if( s.empty() ) {
            return true;
        }
        const unsigned char c = static_cast<unsigned char>( s[0] );
        if( c >= 0x20 && c < 0x7F ) {
            return false; // ASCII text/punctuation
        }
        if( c == 0xD0 || c == 0xD1 ) {
            return false; // Cyrillic
        }
        if( c == 0xE2 && s.size() >= 3 &&
            static_cast<unsigned char>( s[1] ) == 0x80 ) {
            return false; // dashes/quotes
        }
        return true; // box drawing / unknown glyph -> skip (tofu)
    };
    // Title sits on the top border; the border line is interrupted under it
    // (like draw_window_title overwriting the border cell).
    int title_first = -1;
    int title_last = -1;
    for( size_t x = 0; x < mp_aim_title_cells.size(); x++ ) {
        const netplay::sidebar_cell &c = mp_aim_title_cells[x];
        if( !c.text.empty() && c.text != " " && !is_box_glyph( c.text ) ) {
            if( title_first < 0 ) {
                title_first = static_cast<int>( x );
            }
            title_last = static_cast<int>( x );
        }
    }
    const float gap_start = title_first < 0 ? px : px + ( title_first + 1.5f ) * cw;
    const float gap_end = title_last < 0 ? px : px + ( title_last + 1.5f ) * cw;
    const std::string help = "< " + string_format( _( "[%s] show all controls" ), "?" ) + " >";
    const float help_w = ImGui::CalcTextSize( help.c_str() ).x;
    const float help_x = px + pw - help_w - cw;
    const ImU32 border = IM_COL32( 190, 190, 190, 255 );
    const float top_y = py + ch * 0.5f;
    dl->AddLine( ImVec2( px, top_y ), ImVec2( gap_start, top_y ), border );
    dl->AddLine( ImVec2( gap_end, top_y ), ImVec2( px + pw, top_y ), border );
    dl->AddLine( ImVec2( px, py + ph ), ImVec2( help_x + cw * 0.5f, py + ph ), border );
    dl->AddLine( ImVec2( help_x + help_w - cw * 0.5f, py + ph ),
                 ImVec2( px + pw, py + ph ), border );
    dl->AddLine( ImVec2( px, top_y ), ImVec2( px, py + ph ), border );
    dl->AddLine( ImVec2( px + pw, top_y ), ImVec2( px + pw, py + ph ), border );
    for( size_t x = 0; x < mp_aim_title_cells.size(); x++ ) {
        const netplay::sidebar_cell &c = mp_aim_title_cells[x];
        if( c.bg != 0 ) {
            dl->AddRectFilled( ImVec2( px + ( static_cast<float>( x ) + 1 ) * cw, py ),
                               ImVec2( px + ( static_cast<float>( x ) + 2 ) * cw, py + ch ),
                               cataimgui::ImU32_from_color( decode_cell_color( c.bg ) ) );
        }
        if( c.text.empty() || c.text == " " || is_box_glyph( c.text ) ) {
            continue;
        }
        dl->AddText( ImVec2( px + ( static_cast<float>( x ) + 1 ) * cw, py ),
                     cataimgui::ImU32_from_color( decode_cell_color( c.color ) ),
                     c.text.c_str() );
    }
    for( int row = 0; row < mp_aim_panel.height; row++ ) {
        for( int col = 0; col < mp_aim_panel.width; col++ ) {
            const netplay::sidebar_cell &c = mp_aim_panel.cells[
                                                 static_cast<size_t>( row ) * mp_aim_panel.width + col];
            if( c.bg != 0 ) {
                dl->AddRectFilled( ImVec2( px + ( col + 1 ) * cw, py + ( row + 1 ) * ch ),
                                   ImVec2( px + ( col + 2 ) * cw, py + ( row + 2 ) * ch ),
                                   cataimgui::ImU32_from_color( decode_cell_color( c.bg ) ) );
            }
            if( c.text.empty() || c.text == " " ) {
                continue;
            }
            dl->AddText( ImVec2( px + ( col + 1 ) * cw, py + ( row + 1 ) * ch ),
                         cataimgui::ImU32_from_color( decode_cell_color( c.color ) ),
                         c.text.c_str() );
        }
    }
    // Bottom border label, like draw_help_notice (brackets included).
    const float hy = py + ph - ch * 0.5f;
    dl->AddRectFilled( ImVec2( help_x - 2, hy - 1 ),
                       ImVec2( help_x + help_w + 2, hy + ch ),
                       IM_COL32( 0, 0, 0, 255 ) );
    dl->AddText( ImVec2( help_x, hy ), IM_COL32( 230, 230, 230, 255 ), help.c_str() );
}
/* DDA MP v4.0a-121: ranged fire. The client picks a target with the stock
 * select-only cursor on its own map mirror; the host fires the avatar's
 * wielded gun at that offset with Character::fire_gun, so ballistics,
 * ammo, recoil and messages stay on the authoritative side. */
/* DDA MP v4.0a-150/159: tile and creature info for the look cursor. With the
 * native renderer this is a real curses window the game paints itself (same
 * colors, backgrounds and height as the host's look window); the ImGui blit
 * remains only for the non-native replay fallback. The caller owns
 * overlay_begin/end so this and the sidebar share one frame. */
static int mp_native_sidebar_width();
static bool mp_native_render_enabled();
static void mp_native_request_ground_item_json( const tripoint_bub_ms &p );
static void mp_native_request_vehicle_json( const tripoint_bub_ms &p );

static void mp_draw_cursor_info( const snapshot &snap )
{
    tripoint_bub_ms lp;
    tripoint_abs_ms ap;
    if( !mp_cursor_target( snap, ap, lp ) ) {
        return;
    }
    map &here = get_map();
    const visibility_variables cache = here.get_visibility_variables_cache();
    // DDA MP v4.0a-159: the look window is the whole sidebar, exactly like
    // game::look_around: full width, full height, bottom control hints and
    // pre_print_all_tile_info (which adds the overmap place name above the
    // terrain header).
    const int info_w = std::min( TERMX, std::max( 30, mp_native_sidebar_width() ) );
    const int info_h = TERMY;
    const bool right = get_option<std::string>( "SIDEBAR_POSITION" ) == "right";
    const int info_x = right ? std::max( 0, TERMX - info_w ) : 0;
    static catacurses::window mp_info_win;
    static int mp_info_w = -1;
    static int mp_info_h = -1;
    static int mp_info_x = -1;
    if( !mp_info_win || mp_info_w != info_w || mp_info_h != info_h ||
        mp_info_x != info_x ) {
        mp_info_win = catacurses::newwin( info_h, info_w, point( info_x, 0 ) );
        mp_info_w = info_w;
        mp_info_h = info_h;
        mp_info_x = info_x;
    }
    if( !mp_info_win ) {
        return;
    }
    catacurses::window win = mp_info_win;
    werase( win );
    draw_border( win );
    const std::string title = mp_throw_active ? netplay::fork_text( "< <color_green>Throwing</color> >" ) :
                        mp_cursor == mp_cursor_mode::fire ? netplay::fork_text( "< <color_green>Aiming</color> >" ) :
                        mp_cursor == mp_cursor_mode::spell ? netplay::fork_text( "< <color_green>Casting</color> >" ) :
                        _( "< <color_green>Look around</color> >" );
    center_print( win, 0, c_white, title );
    {
        input_context lctxt( "LOOK" );
        lctxt.register_action( "EXTENDED_DESCRIPTION" );
        lctxt.register_action( "TOGGLE_FAST_SCROLL" );
        mvwprintz( win, point( 1, info_h - 3 ), c_light_green, "%s - %s",
                   lctxt.get_desc( "EXTENDED_DESCRIPTION" ),
                   lctxt.get_action_name( "EXTENDED_DESCRIPTION" ) );
        mvwprintz( win, point( 1, info_h - 2 ),
                   mp_look_fast_scroll ? c_light_green : c_green, "%s - %s",
                   lctxt.get_desc( "TOGGLE_FAST_SCROLL" ),
                   lctxt.get_action_name( "TOGGLE_FAST_SCROLL" ) );
    }
    int line = 1;
    // DDA MP v4.0a-370: the look panel is the natural place to ask for the
    // full item tree; compact ground items would otherwise show no contents.
    if( mp_cursor == mp_cursor_mode::look ) {
        mp_native_request_vehicle_json( lp );
        mp_native_request_ground_item_json( lp );
    }
    try {
        g->pre_print_all_tile_info( lp, win, line, info_h - 4, cache );
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "lookinfo: error " ) + e.what() );
        return;
    } catch( ... ) {
        mp_inv_log( "lookinfo: error unknown" );
        return;
    }
    if( mp_native_render_enabled() ) {
        // The regular curses pass paints this window with the exact colors and
        // backgrounds the host uses.
        wnoutrefresh( win );
        return;
    }
    cata_cursesport::WINDOW *raw = win.get<cata_cursesport::WINDOW>();
    if( raw == nullptr ) {
        return;
    }
    const ImGuiIO &io = ImGui::GetIO();
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    const float cw = ImGui::CalcTextSize( "M" ).x;
    const float ch = ImGui::GetTextLineHeight();
    const float x0 = std::max( 0.0f, io.DisplaySize.x - info_w * cw - cw );
    const float x1 = std::min( io.DisplaySize.x, x0 + info_w * cw );
    // Cover the native/pixel sidebar: the host shows this info in exactly that
    // place.
    dl->AddRectFilled( ImVec2( std::max( 0.0f, x0 - cw ), 0.0f ), io.DisplaySize,
                       IM_COL32( 0, 0, 0, 255 ) );
    dl->AddRect( ImVec2( x0 - cw, 0.0f ), ImVec2( x1, info_h * ch ),
                 IM_COL32( 140, 140, 140, 255 ) );
    auto box_glyph = []( const std::string &s ) {
        if( s.empty() ) {
            return true;
        }
        const unsigned char c = static_cast<unsigned char>( s[0] );
        if( c >= 0x20 && c < 0x7F ) {
            return false;
        }
        if( c == 0xD0 || c == 0xD1 ) {
            return false;
        }
        if( c == 0xE2 && s.size() >= 3 && static_cast<unsigned char>( s[1] ) == 0x80 ) {
            return false;
        }
        return true;
    };
    for( int row = 0; row < info_h; row++ ) {
        const int col_begin = 1;
        const int col_end = info_w - 1;
        int col = col_begin;
        while( col < col_end ) {
            const cata_cursesport::cursecell &c = raw->line[row].chars[col];
            if( c.ch.empty() || c.ch == " " ) {
                ++col;
                continue;
            }
            const cata_cursesport::base_color run_col = c.FG;
            std::string run;
            int end = col;
            while( end < col_end ) {
                const cata_cursesport::cursecell &cc = raw->line[row].chars[end];
                if( cc.ch.empty() || cc.ch == " " || cc.FG != run_col ) {
                    break;
                }
                run += cc.ch;
                ++end;
            }
            if( !box_glyph( run ) ) {
                dl->AddText( ImVec2( x0 + col * cw, row * ch ),
                             cataimgui::ImU32_from_color(
                                 decode_cell_color( static_cast<int>( run_col ) ) ),
                             run.c_str() );
            }
            col = end;
        }
    }
}
/* DDA MP v4.0a-379: native look-around on the client. The netplay loop draws
 * the streamed frame itself and never installs game's main ui adaptor, so the
 * stock look_around() had no terrain window to render into. Install the main
 * adaptor for the lifetime of this blocking UI: game::draw() then renders the
 * client mirror (terrain, items, creatures, panels) and runs look_around's own
 * cursor callback, exactly like single player. The adaptor is released when
 * the screen closes and the streamed geometry is restored on the next
 * snapshot. */
#if defined(TILES)
static Uint32 mp_test_look_escape_timer( void *, SDL_TimerID, Uint32 )
{
    SDL_Event ev;
    SDL_zero( ev );
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.down = true;
    ev.key.repeat = false;
    ev.key.key = SDLK_ESCAPE;
    ev.key.scancode = SDL_SCANCODE_ESCAPE;
    SDL_PushEvent( &ev );
    return 0;
}

static int mp_test_look_nudges_left = 0;

static Uint32 mp_test_look_nudge_timer( void *, SDL_TimerID, Uint32 )
{
    // A registered, harmless key makes look_around's input wait return and
    // redraw while the blocking UI is open, so the screenshot callback can
    // capture a completed look frame instead of the single frame drawn before
    // the first input wait. "0" is CENTER: the initial view is already
    // centred on the avatar, so it does not move the camera.
    SDL_Event ev;
    SDL_zero( ev );
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.down = true;
    ev.key.repeat = false;
    ev.key.key = SDLK_0;
    ev.key.scancode = SDL_SCANCODE_0;
    SDL_PushEvent( &ev );
    return --mp_test_look_nudges_left > 0 ? 600 : 0;
}

static int mp_test_construct_dir = 2;

static Uint32 mp_test_construct_dir_timer( void *, SDL_TimerID, Uint32 )
{
    // Headless construction test: pick the direction in the native
    // choose_adjacent() prompt without a focused window (1=left, 2=right,
    // 3=up, 4=down, the same codes the client move hook uses).
    SDL_Event ev;
    SDL_zero( ev );
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.down = true;
    ev.key.repeat = false;
    switch( mp_test_construct_dir ) {
        case 1:
            ev.key.key = SDLK_LEFT;
            ev.key.scancode = SDL_SCANCODE_LEFT;
            break;
        case 3:
            ev.key.key = SDLK_UP;
            ev.key.scancode = SDL_SCANCODE_UP;
            break;
        case 4:
            ev.key.key = SDLK_DOWN;
            ev.key.scancode = SDL_SCANCODE_DOWN;
            break;
        default:
            ev.key.key = SDLK_RIGHT;
            ev.key.scancode = SDL_SCANCODE_RIGHT;
            break;
    }
    SDL_PushEvent( &ev );
    return 0;
}

/* DDA MP v4.0a-386: headless smash-target test. The client now opens the
 * stock choose_adjacent() prompt, which blocks on input; this timer feeds it
 * one direction key from DDA_MP_TEST_SMASH_DIR, so the real native popup is
 * exercised without a focused window. */
static int mp_test_smash_dx = 0;
static int mp_test_smash_dy = 0;
static bool mp_test_smash_shot_ready = false;

static Uint32 mp_test_smash_shot_timer( void *, SDL_TimerID, Uint32 )
{
    // Invalidate the main adaptor so the next choose_direction() redraw runs
    // game::draw() and its draw callbacks, then let the screenshot callback
    // capture the popup while it is still open (the direction key follows).
    mp_test_smash_shot_ready = true;
    g->invalidate_main_ui_adaptor();
    return 0;
}

static Uint32 mp_test_smash_key_timer( void *, SDL_TimerID, Uint32 )
{
    SDL_Event ev;
    SDL_zero( ev );
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.down = true;
    ev.key.repeat = false;
    if( mp_test_smash_dx > 0 ) {
        ev.key.key = mp_test_smash_dy < 0 ? SDLK_KP_9 :
                     mp_test_smash_dy > 0 ? SDLK_KP_3 : SDLK_RIGHT;
        ev.key.scancode = mp_test_smash_dy < 0 ? SDL_SCANCODE_KP_9 :
                          mp_test_smash_dy > 0 ? SDL_SCANCODE_KP_3 : SDL_SCANCODE_RIGHT;
    } else if( mp_test_smash_dx < 0 ) {
        ev.key.key = mp_test_smash_dy < 0 ? SDLK_KP_7 :
                     mp_test_smash_dy > 0 ? SDLK_KP_1 : SDLK_LEFT;
        ev.key.scancode = mp_test_smash_dy < 0 ? SDL_SCANCODE_KP_7 :
                          mp_test_smash_dy > 0 ? SDL_SCANCODE_KP_1 : SDL_SCANCODE_LEFT;
    } else if( mp_test_smash_dy > 0 ) {
        ev.key.key = SDLK_DOWN;
        ev.key.scancode = SDL_SCANCODE_DOWN;
    } else {
        ev.key.key = SDLK_UP;
        ev.key.scancode = SDL_SCANCODE_UP;
    }
    SDL_PushEvent( &ev );
    return 0;
}
#endif

static void mp_run_client_look_around()
{
    if( !mp_native_avatar_ready ) {
        return;
    }
    mp_inv_log( "action: native look open" );
    const unsigned mp_look_t0 = GetTicks();
    shared_ptr_fast<ui_adaptor> mp_main_ui = g->create_or_get_main_ui_adaptor();
    shared_ptr_fast<game::draw_callback_t> mp_shot_cb;
#if defined(TILES)
    SDL_TimerID mp_nudge_timer = 0;
    const char *mp_shot = std::getenv( "DDA_MP_TEST_LOOK_SHOT" );
    const char *mp_auto = std::getenv( "DDA_MP_TEST_LOOK_AUTO" );
    const bool mp_auto_on = mp_auto != nullptr && mp_auto[0] != '\0';
    if( mp_shot != nullptr && mp_shot[0] != '\0' ) {
        const std::string mp_shot_path( mp_shot );
        mp_shot_cb = make_shared_fast<game::draw_callback_t>( [mp_shot_path]() {
            static bool mp_shot_done = false;
            static auto mp_shot_t0 = std::chrono::steady_clock::now();
            if( mp_shot_done ) {
                return;
            }
            if( std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - mp_shot_t0 ).count() < 1200 ) {
                return;
            }
            mp_shot_done = true;
            const bool ok = save_screenshot( mp_shot_path );
            bool written = false;
            if( std::FILE *f = std::fopen( mp_shot_path.c_str(), "rb" ) ) {
                std::fseek( f, 0, SEEK_END );
                written = std::ftell( f ) > 0;
                std::fclose( f );
            }
            mp_inv_log( std::string( ok || written ? "test: look screenshot "
                                       : "test: look screenshot failed " ) + mp_shot_path );
        } );
        g->add_draw_callback( mp_shot_cb );
    }
    if( mp_auto_on ) {
        SDL_AddTimer( 2500, mp_test_look_escape_timer, nullptr );
    }
    // Discard the first look frame and give the screenshot callback a later
    // one: nudge the blocking input wait a few times so look_around redraws.
    if( mp_auto_on || mp_shot_cb ) {
        mp_test_look_nudges_left = 3;
        mp_nudge_timer = SDL_AddTimer( 600, mp_test_look_nudge_timer, nullptr );
    }
#endif
    try {
        g->look_around();
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "native look: error " ) + e.what() );
    } catch( ... ) {
        mp_inv_log( "native look: error unknown" );
    }
#if defined(TILES)
    // If the screen closed before the nudges ran out, stop the timer so no
    // synthetic CENTER key leaks into the netplay loop after look.
    mp_test_look_nudges_left = 0;
    if( mp_nudge_timer != 0 ) {
        SDL_RemoveTimer( mp_nudge_timer );
        mp_nudge_timer = 0;
    }
#endif
    mp_shot_cb = nullptr;
    mp_main_ui = nullptr;
    // game::look_around() resized w_terrain through the main adaptor and moved
    // the camera through u.view_offset. Ask for a fresh streamed frame so the
    // netplay loop re-applies its own canvas geometry and origin.
    netplay::client_request_snapshot();
    mp_inv_log( string_format( "action: native look closed after %u ms", GetTicks() - mp_look_t0 ) );
}

static void mp_run_client_fire()
{
    avatar &cli = get_avatar();
    const item_location weapon = cli.get_wielded_item();
    if( !weapon || !weapon->is_gun() ) {
        mp_inv_log( "fire: no gun wielded" );
        return;
    }
    const int range = weapon->gun_range( &cli );
    target_handler::trajectory traj;
    try {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        traj = target_handler::mode_select_only( cli, range );
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "fire error: " ) + e.what() );
        return;
    } catch( ... ) {
        mp_inv_log( "fire error: unknown" );
        return;
    }
    if( traj.empty() ) {
        mp_inv_log( "fire: cancelled" );
        return;
    }
    const tripoint_bub_ms tgt = traj.back();
    const tripoint_bub_ms from = cli.pos_bub();
    netplay::client_send_intent( "fire", 0,
                                 { tgt.x() - from.x(), tgt.y() - from.y(), 1 } );
    mp_inv_log( string_format( "fire: target %d,%d", tgt.x() - from.x(),
                               tgt.y() - from.y() ) );
}

/* DDA MP v4.0a-131: crafting. The client runs the stock crafting UI on its
 * mirrored avatar (recipe list, availability, batch size), then sends the
 * chosen recipe to the host, which starts the real craft activity on the
 * session avatar. Workbench variants use the host's map at the avatar. */
static void mp_run_client_craft( bool all, const std::string &filter = "",
                                 const recipe_id &goto_recipe = recipe_id() )
{
    if( !mp_native_avatar_ready ) {
        return;
    }
    avatar &you = get_avatar();
    int batch_size = 0;
    std::pair<Character *, const recipe *> chosen;
    try {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        chosen = select_crafter_and_crafting_recipe( batch_size, goto_recipe, &you, filter );
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "craft error: " ) + e.what() );
        return;
    } catch( ... ) {
        mp_inv_log( "craft error: unknown" );
        return;
    }
    if( chosen.second == nullptr ) {
        mp_inv_log( "craft: cancelled" );
        return;
    }
    if( batch_size < 1 ) {
        batch_size = 1;
    }
    netplay::client_send_intent( all ? "craft.all" : "craft", batch_size, {},
                                 chosen.second->ident().str() );
    mp_inv_log( string_format( "craft: %s batch=%d all=%d",
                               chosen.second->ident().str().c_str(), batch_size,
                               all ? 1 : 0 ) );
}

static void mp_run_client_throw( const item &thrown, const std::string &uid,
                                 const tripoint_abs_ms &origin )
{
    avatar &cli = get_avatar();
    const tripoint_abs_ms old_pos = cli.pos_abs();
    item copy = thrown;
    try {
        // Block UI that existed before the session while the stock aiming
        // window is open (same rule as inventory/@).
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        cli.setpos( origin, false );
        g->mp_anchor_map_on( cli, false );
        const target_handler::trajectory traj = target_handler::mode_throw( cli, copy, false );
        if( !traj.empty() ) {
            const tripoint_bub_ms tgt = traj.back();
            const tripoint_bub_ms from = cli.pos_bub();
            netplay::client_send_inventory_uid(
                uid, 't', {}, { tgt.x() - from.x(), tgt.y() - from.y() } );
            mp_inv_log( string_format( "throw: aim %d,%d", tgt.x() - from.x(),
                                       tgt.y() - from.y() ) );
        } else {
            mp_inv_log( "throw: cancelled" );
        }
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "throw error: " ) + e.what() );
    } catch( ... ) {
        mp_inv_log( "throw error: unknown" );
    }
    // Put the client back where it was; the session stream owns the bubble.
    cli.setpos( old_pos, false );
    g->mp_anchor_map_on( cli, true );
}

/* DDA MP v4.0a-171: build something from the client. The legacy path shows a
 * plain uilist of construction groups and a direction list; the native path
 * below runs the stock construction menu against the mirror. */
static void mp_run_client_construct_legacy()
{
    std::vector<construction_group_str_id> groups;
    for( const construction &con : get_constructions() ) {
        if( !con.on_display || con.is_blacklisted() ) {
            continue;
        }
        if( std::find( groups.begin(), groups.end(), con.group ) == groups.end() ) {
            groups.push_back( con.group );
        }
    }
    if( groups.empty() ) {
        return;
    }
    std::sort( groups.begin(), groups.end(),
    []( const construction_group_str_id & a, const construction_group_str_id & b ) {
        return a->name() < b->name();
    } );
    uilist menu;
    menu.text = netplay::fork_text( "Construct what?" );
    menu.title = netplay::fork_text( "Construction" );
    for( const construction_group_str_id &g : groups ) {
        menu.addentry( g->name() );
    }
    menu.query();
    if( menu.ret < 0 || menu.ret >= static_cast<int>( groups.size() ) ) {
        return;
    }
    const construction_group_str_id chosen = groups[menu.ret];
    static const int dxs[8] = { 0, 1, 1, 1, 0, -1, -1, -1 };
    static const int dys[8] = { -1, -1, 0, 1, 1, 1, 0, -1 };
    static const char *arrows[8] = { "\u2191", "\u2197", "\u2192", "\u2198",
                                     "\u2193", "\u2199", "\u2190", "\u2196" };
    uilist dir;
    dir.text = netplay::fork_text( "Construct where?" );
    dir.title = chosen->name();
    for( int i = 0; i < 8; i++ ) {
        dir.addentry( arrows[i] );
    }
    dir.query();
    if( dir.ret < 0 || dir.ret >= 8 ) {
        return;
    }
    netplay::client_send_intent( "construct", 0, { dxs[dir.ret], dys[dir.ret] },
                                 chosen.str() );
}

/* DDA MP v4.0a-380: native construction screen on the client (P3-12). The
 * stock construction_menu() lists categories and stages with skills, tools,
 * components and time, checks availability against the client's mirror, and
 * place_construction() shows the map preview and chooses the tile. A commit
 * hook replaces the local component consumption/activity with the construct
 * intent, so the host still validates and mutates the authoritative world. */
static void mp_run_client_construct()
{
    if( !mp_native_avatar_ready ) {
        return;
    }
    if( !mp_native_render_enabled() ) {
        mp_run_client_construct_legacy();
        return;
    }
    mp_inv_log( "action: native construction open" );
    const unsigned mp_con_t0 = GetTicks();
    shared_ptr_fast<ui_adaptor> mp_main_ui = g->create_or_get_main_ui_adaptor();
    shared_ptr_fast<game::draw_callback_t> mp_shot_cb;
#if defined(TILES)
    SDL_TimerID mp_dir_timer = 0;
    if( const char *mp_shot = std::getenv( "DDA_MP_TEST_CONSTRUCT_SHOT" );
        mp_shot != nullptr && mp_shot[0] != '\0' ) {
        const std::string mp_shot_path( mp_shot );
        mp_shot_cb = make_shared_fast<game::draw_callback_t>( [mp_shot_path]() {
            static bool mp_shot_done = false;
            static auto mp_shot_t0 = std::chrono::steady_clock::now();
            if( mp_shot_done ) {
                return;
            }
            if( std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - mp_shot_t0 ).count() < 1200 ) {
                return;
            }
            mp_shot_done = true;
            const bool ok = save_screenshot( mp_shot_path );
            bool written = false;
            if( std::FILE *f = std::fopen( mp_shot_path.c_str(), "rb" ) ) {
                std::fseek( f, 0, SEEK_END );
                written = std::ftell( f ) > 0;
                std::fclose( f );
            }
            mp_inv_log( std::string( ok || written ? "test: construction screenshot "
                                       : "test: construction screenshot failed " ) +
                        mp_shot_path );
        } );
        g->add_draw_callback( mp_shot_cb );
    }
    if( std::getenv( "DDA_MP_TEST_CONSTRUCT_AUTO" ) != nullptr ) {
        SDL_AddTimer( 2500, mp_test_look_escape_timer, nullptr );
    }
#endif
    const construction_commit commit =
    []( const construction & con, const tripoint_bub_ms & pnt ) {
        // The stock menu validated the tile against the mirror; the host
        // repeats the check and consumes the session avatar's components.
        const tripoint_bub_ms av = get_avatar().pos_bub();
        const int dx = pnt.x() - av.x();
        const int dy = pnt.y() - av.y();
        if( ( dx == 0 && dy == 0 ) || std::abs( dx ) > 1 || std::abs( dy ) > 1 ||
            pnt.z() != av.z() ) {
            mp_inv_log( string_format( "action: native construction skipped %s dx=%d dy=%d dz=%d",
                                       con.group.str(), dx, dy, pnt.z() - av.z() ) );
            return;
        }
        netplay::client_send_intent( "construct", 0, { dx, dy }, con.group.str() );
        mp_inv_log( string_format( "action: native construction %s at %d,%d",
                                   con.group.str(), dx, dy ) );
    };
    try {
#if defined(TILES)
        if( const char *test_group = std::getenv( "DDA_MP_TEST_CONSTRUCT_GROUP" );
            test_group != nullptr && test_group[0] != '\0' ) {
            // Headless path: skip the modal list, but keep the stock location
            // validation, preview and direction prompt.
            if( const char *dir = std::getenv( "DDA_MP_TEST_CONSTRUCT_DIR" );
                dir != nullptr && dir[0] != '\0' ) {
                const int code = std::atoi( dir );
                mp_test_construct_dir = code == 1 || code == 3 || code == 4 ? code : 2;
            } else {
                mp_test_construct_dir = 2;
            }
            const construction_group_str_id group( test_group );
            if( !group.is_valid() ) {
                mp_inv_log( std::string( "action: native construction unknown group " ) +
                            test_group );
            } else {
                mp_dir_timer = SDL_AddTimer( 1200, mp_test_construct_dir_timer, nullptr );
                place_construction( { group }, commit );
            }
        } else
#endif
        {
            construction_menu( false, commit );
        }
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "native construction: error " ) + e.what() );
    } catch( ... ) {
        mp_inv_log( "native construction: error unknown" );
    }
#if defined(TILES)
    if( mp_dir_timer != 0 ) {
        SDL_RemoveTimer( mp_dir_timer );
        mp_dir_timer = 0;
    }
#endif
    mp_shot_cb = nullptr;
    mp_main_ui = nullptr;
    netplay::client_request_snapshot();
    mp_inv_log( string_format( "action: native construction closed after %u ms",
                               GetTicks() - mp_con_t0 ) );
}

/* DDA MP v4.0a-174: custom action-menu id for "help the busy player". It is
 * higher than NUM_ACTIONS but handled before the category checks. */
static constexpr int MP_ACTION_HELP_NEARBY = 91000;
/// DDA MP v4.0a-198: read-only vehicle status entry.
static constexpr int MP_ACTION_VEHICLE_INFO = 91001;
/// DDA MP v4.0a-201: refuel vehicle from carried fuel.
static constexpr int MP_ACTION_VEHICLE_REFUEL = 91002;
/// DDA MP v4.0a-204: damaged vehicle parts / repair.
static constexpr int MP_ACTION_VEHICLE_PARTS = 91003;
/// Whether this client believes it is currently helping (drives the stop
/// confirmation). The host is authoritative: EVENT_HELP resets it when the
/// assistance ends or a request is refused.
static bool mp_client_helping = false;
/// DDA MP v4.0a-191: NPC used by the last mission-offer request.
static int mp_mission_dx = 0;
static int mp_mission_dy = 0;
/// DDA MP v4.0a-217: when the headless test accepted a mission (0 = never).
static std::chrono::steady_clock::time_point mp_test_mission_accepted{};
/// DDA MP v4.0a-193: NPC used by the last barter request.
static int mp_trade_dx = 0;
static int mp_trade_dy = 0;

/* DDA MP v4.0a-176: walking into another player shows the interaction menu
 * instead of attacking, like walking into an NPC in single player. */
static void mp_run_player_interact( const std::string &name, const std::string &activity )
{
    // DDA MP test hook: a scripted walk must not stop in a modal menu.
    if( const char *dismiss = std::getenv( "DDA_MP_TEST_DISMISS_MENUS" );
        dismiss != nullptr && dismiss[0] != '\0' ) {
        mp_inv_log( string_format( "interact dismissed: %s", name ) );
        return;
    }
    uilist menu;
    menu.text = string_format( netplay::fork_text( "Player: %s" ), name );
    int help_idx = -1;
    if( !activity.empty() ) {
        help_idx = 0;
        menu.addentry( string_format( netplay::fork_text( "Help: %s" ),
                                      netplay::fork_text( activity.c_str() ) ) );
    }
    menu.addentry( netplay::fork_text( "Close" ) );
    mp_inv_log( string_format( "interact open: %s activity=%s", name, activity ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    mp_inv_log( string_format( "interact: %s activity=%s ret=%d", name, activity, menu.ret ) );
    if( help_idx >= 0 && menu.ret == help_idx ) {
        // Already helping (this or another player): the host's help command
        // stops the assistance, so ask first, exactly like the action menu.
        if( mp_client_helping &&
            !query_yn( netplay::fork_text( "Stop helping?" ) ) ) {
            return;
        }
        netplay::client_send_intent( "help", 0, {} );
        mp_client_helping = !mp_client_helping;
    }
}

/* DDA MP v4.0a-181: text chat to every player. Shared by the direct 'T' key
 * and the action-menu entry, which used to fall through to the host and
 * report "not available". */
static void mp_run_client_chat()
{
    string_input_popup pop;
    pop.title( netplay::fork_text( "Chat message" ) );
    pop.max_length( 200 );
    pop.width( 60 );
    std::string msg;
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        msg = pop.query_string();
    }
    if( !msg.empty() ) {
        netplay::client_send_intent( "chat", 0, {}, msg );
    }
}

/* DDA MP v4.0a-188: common-NPC encounter menu. "Look" moves the client's look
 * cursor onto the NPC tile. Dialogue/trade/missions still live on the host and
 * need a dedicated network protocol. */
static void mp_run_npc_interact( const std::string &name, int dx, int dy )
{
    if( const char *dismiss = std::getenv( "DDA_MP_TEST_DISMISS_MENUS" );
        dismiss != nullptr && dismiss[0] != '\0' ) {
        mp_inv_log( string_format( "npc interact dismissed: %s %d,%d", name, dx, dy ) );
        return;
    }
    uilist menu;
    menu.text = string_format( netplay::fork_text( "NPC: %s" ), name );
    menu.addentry( netplay::fork_text( "Talk" ) );
    menu.addentry( netplay::fork_text( "Missions" ) );
    menu.addentry( netplay::fork_text( "Turn in" ) );
    menu.addentry( netplay::fork_text( "Look" ) );
    menu.addentry( netplay::fork_text( "Trade" ) );
    menu.addentry( netplay::fork_text( "Close" ) );
    mp_inv_log( string_format( "npc interact open: %s %d,%d", name, dx, dy ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    if( menu.ret == 0 ) {
        netplay::client_send_intent( "talk_npc", 0, { dx, dy } );
        mp_inv_log( string_format( "npc talk requested: %s %d,%d", name, dx, dy ) );
    } else if( menu.ret == 1 ) {
        mp_mission_dx = dx;
        mp_mission_dy = dy;
        netplay::client_send_intent( "mission_offers", 0, { dx, dy } );
        mp_inv_log( string_format( "npc missions requested: %s %d,%d", name, dx, dy ) );
    } else if( menu.ret == 2 ) {
        mp_mission_dx = dx;
        mp_mission_dy = dy;
        netplay::client_send_intent( "mission_turnin_list", 0, { dx, dy } );
        mp_inv_log( string_format( "npc turnin requested: %s %d,%d", name, dx, dy ) );
    } else if( menu.ret == 3 ) {
        mp_cursor = mp_cursor_mode::look;
        mp_cursor_dx = dx;
        mp_cursor_dy = dy;
    } else if( menu.ret == 4 ) {
        mp_trade_dx = dx;
        mp_trade_dy = dy;
        netplay::client_send_intent( "trade_list", 0, { dx, dy, 0 } );
        mp_inv_log( string_format( "npc trade requested: %s %d,%d", name, dx, dy ) );
    }
}

/* DDA MP v4.0a-189: one streamed dialogue step. The host sends the line and
 * numbered options; the chosen host response index goes back as an intent. */
static std::string mp_localize_field( const std::string &field );

static void mp_run_dialogue( const std::string &payload )
{
    const std::string::size_type first = payload.find( '\x1f' );
    std::string line = first == std::string::npos ? payload : payload.substr( 0, first );
    if( !line.empty() && line[0] == '\x0a' ) {
        const std::string::size_type sep = line.find( '\x0b', 1 );
        if( sep != std::string::npos ) {
            line = netplay::format_event_text(
                       std::string( "\x03" ) + line.substr( 1, sep - 1 ) + '\x1f' +
                       line.substr( sep + 1 ) );
        }
    }
    std::vector<std::pair<int, std::string>> options;
    if( first != std::string::npos ) {
        const std::string rest = payload.substr( first + 1 );
        std::string::size_type pos = 0;
        while( pos <= rest.size() ) {
            const std::string::size_type sep = rest.find( '\x1f', pos );
            const std::string item = rest.substr( pos, sep == std::string::npos
                                                  ? std::string::npos : sep - pos );
            const std::string::size_type us = item.find( '\x1e' );
            if( us != std::string::npos ) {
                options.emplace_back( std::atoi( item.substr( 0, us ).c_str() ),
                                      item.substr( us + 1 ) );
            }
            if( sep == std::string::npos ) {
                break;
            }
            pos = sep + 1;
        }
    }
    uilist menu;
    menu.text = line.empty() ? netplay::fork_text( "Conversation" ) : line;
    for( const auto &opt : options ) {
        const std::string label = mp_localize_field( opt.second );
        menu.addentry( label );
        mp_inv_log( "dialogue option: " + label );
    }
    mp_inv_log( string_format( "dialogue open: line=%d options=%d",
                               static_cast<int>( line.size() ),
                               static_cast<int>( options.size() ) ) );
    mp_inv_log( "dialogue line: " + line.substr( 0, 160 ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    int chosen = -1;
    if( menu.ret >= 0 && menu.ret < static_cast<int>( options.size() ) ) {
        chosen = options[menu.ret].first;
    }
    netplay::client_send_intent( "dialogue_choice", 0, { chosen } );
    mp_inv_log( string_format( "dialogue: line=%d options=%d chosen=%d",
                               static_cast<int>( line.size() ),
                               static_cast<int>( options.size() ), chosen ) );
}

/* DDA MP v4.0a-191: mission offer list from an NPC. Payload entries are
 * "<index>\x1e<name>"; accepting sends the host index back. */
static std::string mp_localize_field( const std::string &field );

static void mp_run_mission_offers( const std::string &payload )
{
    std::vector<std::pair<int, std::string>> offers;
    std::string::size_type pos = 0;
    while( pos <= payload.size() ) {
        const std::string::size_type sep = payload.find( '\x1f', pos );
        const std::string item = payload.substr( pos, sep == std::string::npos
                                                  ? std::string::npos : sep - pos );
        const std::string::size_type us = item.find( '\x1e' );
        if( us != std::string::npos ) {
            offers.emplace_back( std::atoi( item.substr( 0, us ).c_str() ),
                                 item.substr( us + 1 ) );
        }
        if( sep == std::string::npos ) {
            break;
        }
        pos = sep + 1;
    }
    if( offers.empty() ) {
        return;
    }
    for( const auto &offer : offers ) {
        mp_inv_log( "missions: offer name=" + mp_localize_field( offer.second ) );
    }
    // DDA MP test hook: accept the first offer without opening the menu.
    if( const char *auto_mission = std::getenv( "DDA_MP_TEST_MISSION_AUTO" );
        auto_mission != nullptr && auto_mission[0] != '\0' ) {
        static bool mp_test_mission_done = false;
        if( mp_test_mission_done ) {
            return;
        }
        mp_test_mission_done = true;
        netplay::client_send_intent(
            "mission_accept", 0,
            { mp_mission_dx, mp_mission_dy, offers.front().first } );
        // DDA MP v4.0a-217: remember when the test accepted, so the view loop
        // can request the turn-in list for the same NPC a few seconds later.
        mp_test_mission_accepted = std::chrono::steady_clock::now();
        mp_inv_log( string_format( "missions auto-accept: index=%d offers=%d",
                                   offers.front().first, static_cast<int>( offers.size() ) ) );
        return;
    }
    uilist menu;
    menu.text = netplay::fork_text( "Available missions" );
    for( const auto &offer : offers ) {
        menu.addentry( mp_localize_field( offer.second ) );
    }
    menu.addentry( netplay::fork_text( "Close" ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    mp_inv_log( string_format( "missions: offers=%d ret=%d",
                               static_cast<int>( offers.size() ), menu.ret ) );
    if( menu.ret >= 0 && menu.ret < static_cast<int>( offers.size() ) ) {
        netplay::client_send_intent(
            "mission_accept", 0,
            { mp_mission_dx, mp_mission_dy, offers[menu.ret].first } );
    }
}

/* DDA MP v4.0a-192: missions ready to turn in. Payload entries are
 * "<uid>\x1e<name>"; the uid identifies the host mission. */
/* DDA MP v4.0a-202: fields prefixed with \x05 carry an untranslated msgid
 * (game catalog), fields prefixed with \x06 carry an item type id. Resolve both
 * with the client's own language/data. */
static std::string mp_localize_field( const std::string &field )
{
    if( field.empty() ) {
        return field;
    }
    if( field[0] == '\x05' ) {
        const std::string msgid = field.substr( 1 );
        std::string out = to_translation( msgid ).translated();
        if( out == msgid ) {
            out = netplay::fork_text( msgid.c_str() );
        }
        return out;
    }
    if( field[0] == '\x06' ) {
        const itype_id id( field.substr( 1 ) );
        if( item::type_is_defined( id ) ) {
            return item::nname( id );
        }
        return field.substr( 1 );
    }
    if( field[0] == '\x07' || field[0] == '\x08' ) {
        const mission_type_id id( field.substr( 1 ) );
        const mission_type *type = id.is_valid() ? mission_type::get( id ) : nullptr;
        if( type != nullptr ) {
            return field[0] == '\x07' ? type->tname() : type->description.translated();
        }
        return field.substr( 1 );
    }
    return field;
}

static void mp_run_mission_turnins( const std::string &payload )
{
    std::vector<std::pair<int, std::string>> entries;
    std::string::size_type pos = 0;
    while( pos <= payload.size() ) {
        const std::string::size_type sep = payload.find( '\x1f', pos );
        const std::string item = payload.substr( pos, sep == std::string::npos
                                                  ? std::string::npos : sep - pos );
        const std::string::size_type us = item.find( '\x1e' );
        if( us != std::string::npos ) {
            entries.emplace_back( std::atoi( item.substr( 0, us ).c_str() ),
                                  item.substr( us + 1 ) );
        }
        if( sep == std::string::npos ) {
            break;
        }
        pos = sep + 1;
    }
    if( entries.empty() ) {
        return;
    }
    uilist menu;
    menu.text = netplay::fork_text( "Turn in" );
    for( const auto &e : entries ) {
        menu.addentry( mp_localize_field( e.second ) );
    }
    menu.addentry( netplay::fork_text( "Close" ) );
    // DDA MP test hook: pick the first entry without a menu (headless runs).
    int pick = -1;
    if( const char *auto_turnin = std::getenv( "DDA_MP_TEST_TURNIN_AUTO" );
        auto_turnin != nullptr && auto_turnin[0] != '\0' ) {
        pick = 0;
        mp_inv_log( "missions auto-turnin: index=0" );
    } else {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
        pick = menu.ret;
    }
    if( pick >= 0 && pick < static_cast<int>( entries.size() ) ) {
        netplay::client_send_intent(
            "mission_turnin", 0,
            { mp_mission_dx, mp_mission_dy, entries[pick].first } );
    }
    mp_inv_log( string_format( "missions: turnin=%d ret=%d",
                               static_cast<int>( entries.size() ), pick ) );
}

/* DDA MP v4.0a-191: read-only journal of missions assigned to this session. */
static void mp_run_mission_journal( const std::string &payload )
{
    struct journal_entry {
        std::string name;
        std::string status;
        std::string desc;
    };
    std::vector<journal_entry> entries;
    std::string::size_type pos = 0;
    while( pos <= payload.size() ) {
        const std::string::size_type sep = payload.find( '\x1f', pos );
        const std::string item = payload.substr( pos, sep == std::string::npos
                                                  ? std::string::npos : sep - pos );
        const std::string::size_type s1 = item.find( '\x1e' );
        const std::string::size_type s2 = s1 == std::string::npos
                                          ? std::string::npos : item.find( '\x1e', s1 + 1 );
        if( s2 != std::string::npos ) {
            entries.push_back( { mp_localize_field( item.substr( 0, s1 ) ),
                                 mp_localize_field( item.substr( s1 + 1, s2 - s1 - 1 ) ),
                                 mp_localize_field( item.substr( s2 + 1 ) ) } );
        }
        if( sep == std::string::npos ) {
            break;
        }
        pos = sep + 1;
    }
    if( entries.empty() ) {
        return;
    }
    uilist menu;
    menu.text = netplay::fork_text( "Mission journal" );
    for( const journal_entry &e : entries ) {
        menu.addentry( e.name + " (" + e.status + ")" );
    }
    menu.addentry( netplay::fork_text( "Close" ) );
    mp_inv_log( string_format( "missions: journal open entries=%d",
                               static_cast<int>( entries.size() ) ) );
    menu.query();
    if( menu.ret >= 0 && menu.ret < static_cast<int>( entries.size() ) ) {
        const journal_entry &e = entries[menu.ret];
        popup( e.status + "\n\n" + e.desc );
    }
    mp_inv_log( string_format( "missions: journal=%d ret=%d",
                               static_cast<int>( entries.size() ), menu.ret ) );
}

/* DDA MP v4.0a-341: native trade UI on the client. The host streams a tagged
 * NPC snapshot; trade_ui runs on the mirror and the chosen uid lists travel
 * back as trade_commit. */
static std::string mp_test_auto_trade_uid;
struct mp_remote_trade_view {
    bool trader_side = false;
    std::string uid;
    int price = 0;
    std::string json;
};
static void mp_run_native_trade( const std::string &payload )
{
    int dx = 0;
    int dy = 0;
    int cost = 0;
    npc trader;
    std::vector<mp_remote_trade_view> remote;
    try {
        JsonValue jv = json_loader::from_string( payload );
        JsonObject root = jv.get_object();
        dx = root.get_int( "dx" );
        dy = root.get_int( "dy" );
        cost = root.get_int( "cost" );
        trader.deserialize( root.get_object( "npc" ) );
        if( root.has_array( "remote" ) ) {
            for( JsonObject e : root.get_array( "remote" ) ) {
                mp_remote_trade_view r;
                r.trader_side = e.get_int( "side" ) == 0;
                r.uid = e.get_string( "uid" );
                r.price = e.get_int( "price" );
                r.json = e.get_string( "json" );
                remote.push_back( std::move( r ) );
            }
        }
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "native trade parse error: " ) + e.what() );
        return;
    } catch( ... ) {
        mp_inv_log( "native trade parse error" );
        return;
    }
    mp_inv_log( string_format( "native trade: npc=%s dx=%d dy=%d cost=%d remote=%d",
                               trader.get_name().c_str(), dx, dy, cost,
                               static_cast<int>( remote.size() ) ) );
    if( const char *auto_trade = std::getenv( "DDA_MP_TEST_NATIVE_TRADE_AUTO" );
        auto_trade != nullptr && auto_trade[0] != '\0' ) {
        const std::string auto_mode( auto_trade );
        if( auto_mode == "remote_buy" || auto_mode == "remote_sell" ) {
            const bool trader_side = auto_mode == "remote_buy";
            const mp_remote_trade_view *pick = nullptr;
            for( const mp_remote_trade_view &r : remote ) {
                if( r.trader_side == trader_side && !r.uid.empty() &&
                    r.json.find( "mp_trade_test" ) != std::string::npos ) {
                    pick = &r;
                    break;
                }
            }
            if( pick == nullptr ) {
                for( const mp_remote_trade_view &r : remote ) {
                    if( r.trader_side == trader_side && !r.uid.empty() ) {
                        pick = &r;
                        break;
                    }
                }
            }
            if( pick == nullptr ) {
                mp_inv_log( "native trade auto: no remote row" );
                return;
            }
            std::ostringstream os;
            JsonOut js( os );
            js.start_object();
            js.member( "dx", dx );
            js.member( "dy", dy );
            js.member( "cost", cost );
            js.member( "delta_bank", 0 );
            js.member( "you" );
            js.start_array();
            if( !trader_side ) {
                js.start_object();
                js.member( "uid", pick->uid );
                js.member( "count", 1 );
                js.end_object();
            }
            js.end_array();
            js.member( "trader" );
            js.start_array();
            if( trader_side ) {
                js.start_object();
                js.member( "uid", pick->uid );
                js.member( "count", 1 );
                js.end_object();
            }
            js.end_array();
            js.end_object();
            mp_test_auto_trade_uid = pick->uid;
            netplay::client_send_intent( "trade_commit", 0, {}, os.str() );
            mp_inv_log( string_format( "native trade auto: remote %s uid=%s",
                                       trader_side ? "buy" : "sell",
                                       pick->uid.c_str() ) );
            return;
        }
        if( auto_mode == "buy" ) {
            // Test path: buy one item from the trader, skip the UI.
            std::string uid;
            for( item *it : trader.inv_dump() ) {
                if( it != nullptr ) {
                    uid = it->get_var( "mp_uid", std::string() );
                    if( !uid.empty() ) {
                        break;
                    }
                }
            }
            if( uid.empty() ) {
                mp_inv_log( "native trade auto: trader has no tagged item" );
                return;
            }
            std::ostringstream os;
            JsonOut js( os );
            js.start_object();
            js.member( "dx", dx );
            js.member( "dy", dy );
            js.member( "cost", cost );
            js.member( "delta_bank", 0 );
            js.member( "you" );
            js.start_array();
            js.end_array();
            js.member( "trader" );
            js.start_array();
            js.start_object();
            js.member( "uid", uid );
            js.member( "count", 1 );
            js.end_object();
            js.end_array();
            js.end_object();
            mp_test_auto_trade_uid = uid;
            netplay::client_send_intent( "trade_commit", 0, {}, os.str() );
            mp_inv_log( string_format( "native trade auto: buy uid=%s", uid.c_str() ) );
            return;
        }
        // Test path: sell the wielded item, skip the interactive UI.
        const item_location sold = get_avatar().get_wielded_item();
        if( !sold ) {
            mp_inv_log( "native trade auto: no wielded item" );
            return;
        }
        const std::string uid = sold->get_var( "mp_uid", std::string() );
        if( uid.empty() ) {
            mp_inv_log( "native trade auto: no uid" );
            return;
        }
        std::ostringstream os;
        JsonOut js( os );
        js.start_object();
        js.member( "dx", dx );
        js.member( "dy", dy );
        js.member( "cost", cost );
        js.member( "delta_bank", 0 );
        js.member( "you" );
        js.start_array();
        js.start_object();
        js.member( "uid", uid );
        js.member( "count", 1 );
        js.end_object();
        js.end_array();
        js.member( "trader" );
        js.start_array();
        js.end_array();
        js.end_object();
        netplay::client_send_intent( "trade_commit", 0, {}, os.str() );
        mp_inv_log( string_format( "native trade auto: sell uid=%s", uid.c_str() ) );
        return;
    }
    // DDA MP v4.0a-358: materialise host-streamed map/vehicle/shop rows on two
    // scratch tiles, then feed them to the stock trade UI. The host commit
    // resolves the stable uids against the real locations.
    map &here = get_map();
    const tripoint_bub_ms scratch_trader( 2, 2, 0 );
    const tripoint_bub_ms scratch_you( 2, 3, 0 );
    struct mp_trade_scratch {
        map &m;
        tripoint_bub_ms p;
        ter_id ter;
        furn_id furn;
        ~mp_trade_scratch() {
            m.i_clear( p );
            m.ter_set( p, ter );
            m.furn_set( p, furn );
        }
    } guard_trader{ here, scratch_trader, here.ter( scratch_trader ),
                    here.furn( scratch_trader ) },
      guard_you{ here, scratch_you, here.ter( scratch_you ), here.furn( scratch_you ) };
    static const ter_id t_floor( "t_floor" );
    static const furn_id f_null( "f_null" );
    static const faction_id faction_your_followers( "your_followers" );
    for( const tripoint_bub_ms &p : { scratch_trader, scratch_you } ) {
        here.ter_set( p, t_floor );
        here.furn_set( p, f_null );
        here.i_clear( p );
    }
    int remote_added = 0;
    for( const mp_remote_trade_view &r : remote ) {
        if( r.uid.empty() || r.json.empty() ) {
            continue;
        }
        try {
            JsonValue jv = json_loader::from_string( r.json );
            item it;
            it.deserialize( jv.get_object() );
            it.set_var( "mp_uid", r.uid );
            it.set_var( "mp_trade_price", std::to_string( r.price ) );
            it.set_owner( r.trader_side ? trader.get_fac_id() : faction_your_followers );
            here.add_item_or_charges( r.trader_side ? scratch_trader : scratch_you,
                                      it, false );
            ++remote_added;
        } catch( ... ) {
            // Malformed row: keep the rest of the trade usable.
        }
    }
    mp_inv_log( string_format( "native trade: remote rows added=%d", remote_added ) );
    trade_ui ui( get_avatar(), trader, cost, _( "Trade" ) );
    ui.add_remote_map_items( true, scratch_trader );
    ui.add_remote_map_items( false, scratch_you );
    const trade_ui::trade_result_t result = ui.perform_trade();
    mp_inv_log( string_format( "native trade: traded=%d balance=%d",
                               result.traded ? 1 : 0, result.balance ) );
    if( !result.traded ) {
        return;
    }
    std::ostringstream os;
    JsonOut js( os );
    js.start_object();
    js.member( "dx", dx );
    js.member( "dy", dy );
    js.member( "cost", cost );
    js.member( "delta_bank", result.delta_bank );
    js.member( "you" );
    js.start_array();
    for( const trade_ui::entry_t &e : result.items_you ) {
        if( !e.first ) {
            continue;
        }
        const std::string uid = e.first->get_var( "mp_uid", std::string() );
        if( uid.empty() ) {
            continue;
        }
        js.start_object();
        js.member( "uid", uid );
        js.member( "count", e.second );
        js.end_object();
    }
    js.end_array();
    js.member( "trader" );
    js.start_array();
    for( const trade_ui::entry_t &e : result.items_trader ) {
        if( !e.first ) {
            continue;
        }
        const std::string uid = e.first->get_var( "mp_uid", std::string() );
        if( uid.empty() ) {
            continue;
        }
        js.start_object();
        js.member( "uid", uid );
        js.member( "count", e.second );
        js.end_object();
    }
    js.end_array();
    js.end_object();
    netplay::client_send_intent( "trade_commit", 0, {}, os.str() );
}

/* DDA MP v4.0a-342: native mission_ui on the client. The host streams
 * serialized mission objects; they are attached to the mirror avatar only for
 * the duration of the UI. */
static void mp_run_native_missions( const std::string &payload )
{
    std::vector<std::unique_ptr<mission>> store;
    try {
        JsonValue jv = json_loader::from_string( payload );
        for( JsonObject jo : jv.get_array() ) {
            auto m = std::make_unique<mission>();
            m->deserialize( jo );
            store.push_back( std::move( m ) );
        }
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "missions: native parse error " ) + e.what() );
        return;
    } catch( ... ) {
        mp_inv_log( "missions: native parse error" );
        return;
    }
    avatar &you = get_avatar();
    std::vector<mission *> active;
    std::vector<mission *> completed;
    std::vector<mission *> failed;
    for( const std::unique_ptr<mission> &m : store ) {
        switch( m->get_status() ) {
            case mission::mission_status::success:
                completed.push_back( m.get() );
                break;
            case mission::mission_status::failure:
                failed.push_back( m.get() );
                break;
            default:
                active.push_back( m.get() );
                break;
        }
    }
    you.set_mission_mirror( std::move( active ), std::move( completed ),
                            std::move( failed ) );
    mp_inv_log( string_format( "missions: native open n=%d",
                               static_cast<int>( store.size() ) ) );
    g->list_missions();
    you.set_mission_mirror( {}, {}, {} );
    mp_inv_log( "missions: native closed" );
}

/* DDA MP v4.0a-193: custom barter window. Payload:
 * "<mode>\x1f<index>\x1e<name>\x1e<price>\x1f..."; mode 0 buys from the NPC,
 * mode 1 sells to it. */
static void mp_run_trade( const std::string &payload )
{
    const std::string::size_type first = payload.find( '\x1f' );
    const int mode = std::atoi( payload.substr( 0, first ).c_str() );
    int reward_credit = 0;
    int own_cash = 0;
    int trader_cash = 0;
    std::string::size_type pos = payload.size();
    if( first != std::string::npos ) {
        const std::string::size_type second = payload.find( '\x1f', first + 1 );
        reward_credit = std::atoi( payload.substr( first + 1,
                                 second == std::string::npos
                                 ? std::string::npos : second - first - 1 ).c_str() );
        pos = second == std::string::npos ? payload.size() : second + 1;
        if( second != std::string::npos ) {
            const std::string::size_type third = payload.find( '\x1f', second + 1 );
            own_cash = std::atoi( payload.substr( second + 1,
                                                  third == std::string::npos
                                                  ? std::string::npos : third - second - 1 ).c_str() );
            pos = third == std::string::npos ? payload.size() : third + 1;
            if( third != std::string::npos ) {
                const std::string::size_type fourth = payload.find( '\x1f', third + 1 );
                trader_cash = std::atoi( payload.substr( third + 1,
                                        fourth == std::string::npos
                                        ? std::string::npos : fourth - third - 1 ).c_str() );
                pos = fourth == std::string::npos ? payload.size() : fourth + 1;
            }
        }
    }
    struct trade_entry {
        int index = 0;
        std::string name;
        int price = 0;
        int count = 1;
        bool charge = false;
    };
    std::vector<trade_entry> entries;
    if( first != std::string::npos ) {
        while( pos <= payload.size() ) {
            const std::string::size_type sep = payload.find( '\x1f', pos );
            const std::string item = payload.substr( pos, sep == std::string::npos
                                                      ? std::string::npos : sep - pos );
            const std::string::size_type s1 = item.find( '\x1e' );
            const std::string::size_type s2 = s1 == std::string::npos
                                              ? std::string::npos : item.find( '\x1e', s1 + 1 );
            const std::string::size_type s3 = s2 == std::string::npos
                                              ? std::string::npos : item.find( '\x1e', s2 + 1 );
            const std::string::size_type s4 = s3 == std::string::npos
                                              ? std::string::npos : item.find( '\x1e', s3 + 1 );
            if( s4 != std::string::npos ) {
                entries.push_back( { std::atoi( item.substr( 0, s1 ).c_str() ),
                                     mp_localize_field( item.substr( s1 + 1, s2 - s1 - 1 ) ),
                                     std::atoi( item.substr( s2 + 1, s3 - s2 - 1 ).c_str() ),
                                     std::atoi( item.substr( s3 + 1, s4 - s3 - 1 ).c_str() ),
                                     item.substr( s4 + 1 ) == "1" } );
            }
            if( sep == std::string::npos ) {
                break;
            }
            pos = sep + 1;
        }
    }
    if( entries.empty() ) {
        return;
    }
    for( const trade_entry &e : entries ) {
        mp_inv_log( string_format( "trade entry: %s price=%d count=%d charge=%d",
                                   e.name, e.price, e.count, e.charge ? 1 : 0 ) );
    }
    // DDA MP test hook: perform one transaction without opening the menu so
    // the host-side transfer path can be checked automatically.
    if( const char *auto_trade = std::getenv( "DDA_MP_TEST_TRADE_AUTO" );
        auto_trade != nullptr && auto_trade[0] != '\0' ) {
        static bool mp_test_trade_done = false;
        if( mp_test_trade_done ) {
            return;
        }
        mp_test_trade_done = true;
        if( mode == 1 ) {
            const trade_entry *pick = &entries.front();
            for( const trade_entry &e : entries ) {
                if( e.price == 0 ) {
                    pick = &e;
                    break;
                }
            }
            netplay::client_send_intent( "trade_sell", 0,
                                         { mp_trade_dx, mp_trade_dy, pick->index, 1 } );
            mp_inv_log( string_format( "trade auto-sell: index=%d price=%d",
                                       pick->index, pick->price ) );
            return;
        }
        for( const trade_entry &e : entries ) {
            if( e.price == 0 ) {
                netplay::client_send_intent( "trade_buy", 0,
                                             { mp_trade_dx, mp_trade_dy, e.index, 1 } );
                mp_inv_log( string_format( "trade auto-buy: index=%d price=%d",
                                           e.index, e.price ) );
                return;
            }
        }
        mp_inv_log( "trade auto-buy: no zero-price entry" );
        return;
    }
    uilist menu;
    menu.text = mode == 1 ? netplay::fork_text( "Trade: sell" )
                : netplay::fork_text( "Trade: buy" );
    menu.text += "\n" + string_format( netplay::fork_text( "Money: %s   Trader: %s" ),
                                       format_money( own_cash ),
                                       format_money( trader_cash ) );
    if( reward_credit > 0 ) {
        menu.text += "  |  " + string_format(
                         netplay::fork_text( "Reward credit: %s" ),
                         format_money( reward_credit ) );
    }
    const int funds = own_cash + reward_credit;
    for( const trade_entry &e : entries ) {
        std::string label = e.name;
        if( e.charge && e.count > 1 ) {
            label += string_format( " x%d", e.count );
        }
        label += "  -  " + format_money( e.price );
        menu.addentry( label );
        // Charge stacks can be bought in smaller amounts, so only whole-item
        // prices are checked here; the host still validates the final deal.
        const bool too_expensive = !e.charge && e.price > 0 &&
                                   ( mode == 1 ? e.price > trader_cash : e.price > funds );
        if( too_expensive ) {
            menu.entries.back().enabled = false;
            menu.entries.back().text_color = c_dark_gray;
        }
    }
    menu.addentry( mode == 1 ? netplay::fork_text( "Buy" ) : netplay::fork_text( "Sell" ) );
    menu.addentry( netplay::fork_text( "Close" ) );
    mp_inv_log( string_format( "trade open: mode=%d entries=%d own=%d trader=%d credit=%d",
                               mode, static_cast<int>( entries.size() ),
                               own_cash, trader_cash, reward_credit ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    const int n = static_cast<int>( entries.size() );
    if( menu.ret >= 0 && menu.ret < n ) {
        const trade_entry &e = entries[menu.ret];
        int amount = 1;
        if( e.charge && e.count > 1 ) {
            std::vector<int> qty;
            for( const int q : { 1, 5, 10, e.count } ) {
                if( q >= 1 && q <= e.count &&
                    std::find( qty.begin(), qty.end(), q ) == qty.end() ) {
                    qty.push_back( q );
                }
            }
            uilist qmenu;
            qmenu.text = netplay::fork_text( "Quantity" );
            for( const int q : qty ) {
                qmenu.addentry( string_format( "%d", q ) );
            }
            qmenu.addentry( netplay::fork_text( "Close" ) );
            qmenu.query();
            if( qmenu.ret < 0 || qmenu.ret >= static_cast<int>( qty.size() ) ) {
                mp_inv_log( "trade: quantity cancelled" );
                return;
            }
            amount = qty[qmenu.ret];
        }
        netplay::client_send_intent( mode == 1 ? "trade_sell" : "trade_buy", 0,
                                     { mp_trade_dx, mp_trade_dy, e.index, amount } );
    } else if( menu.ret == n ) {
        netplay::client_send_intent( "trade_list", 0,
                                     { mp_trade_dx, mp_trade_dy, mode == 1 ? 0 : 1 } );
    }
    mp_inv_log( string_format( "trade: mode=%d entries=%d ret=%d", mode, n, menu.ret ) );
}

/* DDA MP v4.0a-196: read-only bionic list built from the avatar mirror. The
 * engine's own bionics screen activates CBMs through the host avatar in a few
 * paths (ranged bionics, water extractor queries), so it is not mirrored: the
 * client only shows what is installed and its state. */
static void mp_run_bionics()
{
    if( !mp_native_avatar_ready ) {
        mp_inv_log( "ui: status mirror not ready" );
        return;
    }
    avatar &you = get_avatar();
    uilist menu;
    menu.desc_enabled = true;
    menu.title = netplay::fork_text( "Bionics" );
    menu.text = string_format( netplay::fork_text( "Bionic power: %s" ),
                               units::display( you.get_power_level() ) );
    int rows = 0;
    for( const bionic &bio : *you.my_bionics ) {
        std::string label = bio.info().name.translated();
        if( !bio.info().activated ) {
            label += "  (" + netplay::fork_text( "passive" ) + ")";
        } else if( bio.powered ) {
            label += "  (" + netplay::fork_text( "active" ) + ")";
        } else {
            label += "  (" + netplay::fork_text( "ready" ) + ")";
        }
        menu.addentry_desc( static_cast<int>( menu.entries.size() ), false, MENU_AUTOASSIGN,
                            label, bio.info().description.translated() );
        menu.entries.back().text_color = bio.powered ? c_light_green
                                        : bio.info().activated ? c_light_gray : c_dark_gray;
        ++rows;
    }
    if( rows == 0 ) {
        menu.text += "\n" + netplay::fork_text( "No bionics installed." );
    }
    menu.addentry( netplay::fork_text( "Close" ) );
    mp_inv_log( string_format( "ui: bionics open entries=%d", rows ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    mp_inv_log( "ui: bionics closed" );
}

/* DDA MP v4.0a-196: read-only mutation list from the mirror. Activated
 * mutations are marked, but toggling them stays on the host: some activations
 * run effect-on-conditions against the host player. */
static void mp_run_mutations()
{
    if( !mp_native_avatar_ready ) {
        mp_inv_log( "ui: status mirror not ready" );
        return;
    }
    avatar &you = get_avatar();
    uilist menu;
    menu.desc_enabled = true;
    menu.title = netplay::fork_text( "Mutations" );
    int rows = 0;
    for( const auto &mut : you.my_mutations ) {
        if( mut.second.corrupted > 0 || !mut.first->player_display ) {
            continue;
        }
        std::string label = you.mutation_name( mut.first );
        if( mut.first->activated ) {
            label += mut.second.powered ? "  (" + netplay::fork_text( "active" ) + ")"
                     : "  (" + netplay::fork_text( "ready" ) + ")";
        } else {
            label += "  (" + netplay::fork_text( "passive" ) + ")";
        }
        menu.addentry_desc( static_cast<int>( menu.entries.size() ), false, MENU_AUTOASSIGN,
                            label, you.mutation_desc( mut.first ) );
        menu.entries.back().text_color = mut.second.powered ? c_light_green
                                        : mut.first->activated ? c_light_gray : c_dark_gray;
        ++rows;
    }
    if( rows == 0 ) {
        menu.text = netplay::fork_text( "No mutations." );
    }
    menu.addentry( netplay::fork_text( "Close" ) );
    mp_inv_log( string_format( "ui: mutations open entries=%d", rows ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    mp_inv_log( "ui: mutations closed" );
}

/* DDA MP v4.0a-210: spellbook on the mirror; the chosen spell enters the
 * normal netplay cursor so the client can pick a target tile. */
static void mp_run_spellbook( bool recast )
{
    if( !mp_native_avatar_ready ) {
        mp_inv_log( "ui: status mirror not ready" );
        return;
    }
    if( recast ) {
        if( mp_last_spell.empty() ) {
            mp_inv_log( "spell: no previous spell" );
            return;
        }
        netplay::client_send_intent( "cast_spell", 0,
                                     { mp_last_spell_dx, mp_last_spell_dy },
                                     mp_last_spell );
        mp_inv_log( "action: cast_spell recast " + mp_last_spell );
        return;
    }
    avatar &you = get_avatar();
    std::vector<spell_id> ids;
    uilist menu;
    menu.title = netplay::fork_text( "Spells" );
    for( const auto &entry : you.magic->get_spellbook() ) {
        if( !entry.second.is_valid() ) {
            continue;
        }
        ids.push_back( entry.first );
        menu.addentry( entry.second.name() + "  -  " +
                       entry.second.energy_cost_string( you ) );
    }
    if( ids.empty() ) {
        menu.addentry( netplay::fork_text( "No spells." ) );
        menu.entries.back().enabled = false;
    }
    menu.addentry( netplay::fork_text( "Close" ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    if( menu.ret < 0 || menu.ret >= static_cast<int>( ids.size() ) ) {
        return;
    }
    mp_pending_spell = ids[menu.ret].str();
    mp_cursor = mp_cursor_mode::spell;
    mp_cursor_dx = 0;
    mp_cursor_dy = 0;
    mp_inv_log( "spell: select target for " + mp_pending_spell );
}

/* DDA MP v4.0a-210: confirm and ask the host to kill the session character. */
static void mp_run_suicide()
{
    if( !query_yn( netplay::fork_text( "Abandon this character?" ) ) ) {
        return;
    }
    if( !query_yn( netplay::fork_text( "This will kill your character. Continue?" ) ) ) {
        return;
    }
    netplay::client_send_intent( "suicide", 0, {} );
    mp_inv_log( "action: suicide" );
}

/* DDA MP v4.0a-385: native movement-mode picker. The stock menu is rendered
 * locally from the character mirror (names, current mode, switch costs); the
 * host validates and applies the choice to the session avatar. */
static void mp_run_movement_mode()
{
    move_mode_id chosen;
    bool cycle = false;
    if( !choose_movement_mode( chosen, cycle ) ) {
        return;
    }
    const std::string mode = cycle ? "cycle" : chosen.str();
    netplay::client_send_intent( "movement_mode", 0, {}, mode );
    mp_inv_log( string_format( "action: movement_mode %s", mode ) );
}

/* DDA MP v4.0a-386: native smash target picker. The host's smash() calls
 * choose_adjacent( "Smash where?" ), which renders the stock static popup and
 * accepts direction keys or a mouse click on an adjacent tile. The client used
 * to draw its own one-line hint plus a highlight on all eight tiles and only
 * understood direction keys; now it runs the same stock prompt on the mirror
 * and sends the chosen offset to the host as a smash intent. The host still
 * validates the target and resolves the bash/pulp activity. */
static void mp_run_native_smash()
{
    if( !mp_native_avatar_ready ) {
        netplay::client_send_client_action( ACTION_SMASH );
        return;
    }
    const tripoint_bub_ms base = get_avatar().pos_bub();
    // The stock prompt draws through ui_manager; install the game's main
    // adaptor for its lifetime (like the native look screen), so the client
    // mirror stays visible under the popup and draw callbacks/screenshots run.
    shared_ptr_fast<ui_adaptor> mp_main_ui = g->create_or_get_main_ui_adaptor();
#if defined(TILES)
    // Optional capture of the native "Smash where?" popup, like the look and
    // construction shots: choose_adjacent() redraws through ui_manager, so a
    // draw callback can snapshot the popup before the test direction key.
    shared_ptr_fast<game::draw_callback_t> mp_shot_cb;
    SDL_TimerID mp_shot_timer = 0;
    if( const char *mp_shot = std::getenv( "DDA_MP_TEST_SMASH_SHOT" );
        mp_shot != nullptr && mp_shot[0] != '\0' ) {
        const std::string mp_shot_path( mp_shot );
        mp_shot_cb = make_shared_fast<game::draw_callback_t>( [mp_shot_path]() {
            static bool mp_shot_done = false;
            if( mp_shot_done || !mp_test_smash_shot_ready ) {
                return;
            }
            mp_shot_done = true;
            const bool ok = save_screenshot( mp_shot_path );
            bool written = false;
            if( std::FILE *f = std::fopen( mp_shot_path.c_str(), "rb" ) ) {
                std::fseek( f, 0, SEEK_END );
                written = std::ftell( f ) > 0;
                std::fclose( f );
            }
            mp_inv_log( std::string( ok || written ? "test: smash screenshot "
                                       : "test: smash screenshot failed " ) + mp_shot_path );
        } );
        g->add_draw_callback( mp_shot_cb );
        mp_shot_timer = SDL_AddTimer( 1200, mp_test_smash_shot_timer, nullptr );
    }
    SDL_TimerID mp_key_timer = 0;
    if( const char *test_dir = std::getenv( "DDA_MP_TEST_SMASH_DIR" );
        test_dir != nullptr && test_dir[0] != '\0' &&
        std::sscanf( test_dir, "%d,%d", &mp_test_smash_dx, &mp_test_smash_dy ) == 2 ) {
        mp_key_timer = SDL_AddTimer( 1500, mp_test_smash_key_timer, nullptr );
    }
#endif
    const std::optional<tripoint_bub_ms> target =
        choose_adjacent( base, _( "Smash where?" ), debug_mode );
#if defined(TILES)
    if( mp_key_timer != 0 ) {
        SDL_RemoveTimer( mp_key_timer );
        mp_key_timer = 0;
    }
    if( mp_shot_timer != 0 ) {
        SDL_RemoveTimer( mp_shot_timer );
        mp_shot_timer = 0;
    }
    mp_shot_cb = nullptr;
    mp_test_smash_shot_ready = false;
#endif
    mp_main_ui = nullptr;
    // The main adaptor re-lays out w_terrain/camera while the prompt is open;
    // ask for a fresh streamed frame so the netplay canvas takes over again.
    netplay::client_request_snapshot();
    if( !target ) {
        mp_inv_log( "smash: cancelled" );
        return;
    }
    const tripoint_rel_ms dir = *target - base;
    if( ( dir.x() == 0 && dir.y() == 0 ) || dir.z() != 0 ) {
        // The intent carries an x/y offset only; the host has no "smash your
        // own tile" or vertical-target form for it.
        mp_inv_log( "smash: cancelled (no horizontal direction)" );
        return;
    }
    netplay::client_send_intent( "smash", 0, { dir.x(), dir.y() } );
    mp_inv_log( string_format( "smash: target %d,%d", dir.x(), dir.y() ) );
}

/* DDA MP v4.0a-212: run an inventory command on the wielded item. The client
 * only knows the mirror's uid, so the host resolves the real item. */
static bool mp_wielded_uid_command( int key, const char *what )
{
    if( !mp_native_avatar_ready ) {
        mp_inv_log( "ui: status mirror not ready" );
        return false;
    }
    const item_location wielded = get_avatar().get_wielded_item();
    if( !wielded ) {
        mp_inv_log( std::string( "action: " ) + what + " without a wielded item" );
        return false;
    }
    const std::string uid = wielded->get_var( "mp_uid", std::string() );
    if( uid.empty() ) {
        mp_inv_log( std::string( "action: " ) + what + " item has no uid" );
        return false;
    }
    netplay::client_send_inventory_uid( uid, key );
    mp_inv_log( std::string( "action: " ) + what + " uid key=" + std::to_string( key ) );
    return true;
}

/* DDA MP v4.0a-210: armor sorting runs on the mirror; the resulting worn order
 * is sent to the host as stable item uids. */
static void mp_run_sort_armor()
{
    if( !mp_native_avatar_ready ) {
        mp_inv_log( "ui: status mirror not ready" );
        return;
    }
    avatar &you = get_avatar();
    you.worn.sort_armor( you );
    std::vector<item *> items;
    you.worn.inv_dump( items );
    std::string uids;
    for( item *it : items ) {
        if( it == nullptr ) {
            continue;
        }
        const std::string uid = it->get_var( "mp_uid", std::string() );
        if( uid.empty() ) {
            mp_inv_log( "action: sort_armor aborted, missing uid" );
            return;
        }
        if( !uids.empty() ) {
            uids += ',';
        }
        uids += uid;
    }
    if( !uids.empty() ) {
        netplay::client_send_intent( "sort_armor", 0, {}, uids );
    }
    mp_inv_log( string_format( "action: sort_armor items=%d",
                               static_cast<int>( items.size() ) ) );
}

/* DDA MP v4.0a-210: directional drop. Pick a direction, then a multidrop set
 * on the mirror; each item is dropped at the target by the host. */
static void mp_run_dir_drop()
{
    static const int dx[] = { 0, 0, 1, -1, 1, -1, 1, -1 };
    static const int dy[] = { -1, 1, 0, 0, -1, -1, 1, 1 };
    static const char *const names[] = {
        "North", "South", "East", "West", "Northeast", "Northwest",
        "Southeast", "Southwest"
    };
    uilist menu;
    menu.title = netplay::fork_text( "Drop where?" );
    for( const char *name : names ) {
        menu.addentry( netplay::fork_text( name ) );
    }
    menu.addentry( netplay::fork_text( "Close" ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    if( menu.ret < 0 || menu.ret >= 8 ) {
        return;
    }
    const drop_locations picked = game_menus::inv::multidrop( get_avatar() );
    int sent = 0;
    for( const drop_location &dl : picked ) {
        if( !dl.first ) {
            continue;
        }
        const std::string uid = dl.first->get_var( "mp_uid", std::string() );
        if( !uid.empty() ) {
            netplay::client_send_inventory_uid( uid, 'F', {}, { dx[menu.ret], dy[menu.ret] } );
            ++sent;
        }
    }
    mp_inv_log( string_format( "action: dir_drop %d,%d items=%d",
                               dx[menu.ret], dy[menu.ret], sent ) );
}

static void mp_run_grab()
{
    static const int dx[] = { 0, 0, 1, -1, 1, -1, 1, -1 };
    static const int dy[] = { -1, 1, 0, 0, -1, -1, 1, 1 };
    static const char *const names[] = {
        "North", "South", "East", "West", "Northeast", "Northwest",
        "Southeast", "Southwest"
    };
    uilist menu;
    menu.title = netplay::fork_text( "Grab" );
    for( const char *name : names ) {
        menu.addentry( netplay::fork_text( name ) );
    }
    menu.addentry( netplay::fork_text( "Release" ) );
    menu.addentry( netplay::fork_text( "Close" ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    if( menu.ret >= 0 && menu.ret < 8 ) {
        netplay::client_send_intent( "grab", 0, { dx[menu.ret], dy[menu.ret] } );
        mp_inv_log( string_format( "action: grab %d,%d", dx[menu.ret], dy[menu.ret] ) );
    } else if( menu.ret == 8 ) {
        netplay::client_send_intent( "grab_release", 0, {} );
        mp_inv_log( "action: grab_release" );
    }
}


static void mp_run_haul()
{
    uilist menu;
    menu.text = netplay::fork_text( "Hauling" );
    menu.addentry( netplay::fork_text( "Haul everything here" ) );
    menu.addentry( netplay::fork_text( "Stop hauling" ) );
    menu.addentry( netplay::fork_text( "Enable autohaul" ) );
    menu.addentry( netplay::fork_text( "Disable autohaul" ) );
    menu.addentry( netplay::fork_text( "Close" ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    static const char *const orders[] = { "haul_here", "haul_stop",
                                          "autohaul_on", "autohaul_off"
                                        };
    if( menu.ret >= 0 &&
        menu.ret < static_cast<int>( sizeof( orders ) / sizeof( orders[0] ) ) ) {
        netplay::client_send_intent( orders[menu.ret], 0, {} );
        mp_inv_log( string_format( "action: %s", orders[menu.ret] ) );
    }
}

/* DDA MP v4.0a-198: read-only vehicle status window. The host sends the
 * numbers and fuel ids; the client resolves names from its own data. */
static void mp_run_vehicle_info( const std::string &payload )
{
    const std::string::size_type split = payload.find( '\x1f' );
    std::string header = payload.substr( 0, split );
    std::vector<std::string> fields;
    std::string::size_type pos = 0;
    while( pos <= header.size() ) {
        const std::string::size_type sep = header.find( '\x1e', pos );
        fields.push_back( header.substr( pos, sep == std::string::npos
                                        ? std::string::npos : sep - pos ) );
        if( sep == std::string::npos ) {
            break;
        }
        pos = sep + 1;
    }
    if( fields.size() < 8 ) {
        return;
    }
    uilist menu;
    menu.title = netplay::fork_text( "Vehicle" );
    menu.text = fields[0];
    menu.text += "\n" + string_format( netplay::fork_text( "Speed: %d mph   Cruise: %d mph" ),
                                       std::atoi( fields[1].c_str() ),
                                       std::atoi( fields[2].c_str() ) );
    menu.text += "\n" + ( std::atoi( fields[3].c_str() ) != 0
                          ? netplay::fork_text( "Engine: on" )
                          : netplay::fork_text( "Engine: off" ) );
    menu.text += "\n" + string_format( netplay::fork_text( "Battery: %d/%d kJ" ),
                                       std::atoi( fields[4].c_str() ),
                                       std::atoi( fields[5].c_str() ) );
    menu.text += "\n" + string_format( netplay::fork_text( "Parts: %d   Damaged: %d" ),
                                       std::atoi( fields[6].c_str() ),
                                       std::atoi( fields[7].c_str() ) );
    if( split != std::string::npos ) {
        std::string::size_type fuel_pos = split + 1;
        while( fuel_pos <= payload.size() ) {
            const std::string::size_type sep = payload.find( '\x1f', fuel_pos );
            const std::string fuel = payload.substr( fuel_pos, sep == std::string::npos
                                                    ? std::string::npos : sep - fuel_pos );
            const std::string::size_type us = fuel.find( '\x1e' );
            if( us != std::string::npos && us > 0 ) {
                const itype_id fid( fuel.substr( 0, us ) );
                menu.text += "\n" + string_format( netplay::fork_text( "Fuel: %s %d" ),
                                                   item::nname( fid ),
                                                   std::atoi( fuel.substr( us + 1 ).c_str() ) );
            }
            if( sep == std::string::npos ) {
                break;
            }
            fuel_pos = sep + 1;
        }
    }
    menu.addentry( netplay::fork_text( "Close" ) );
    mp_inv_log( string_format( "ui: vehicle info open parts=%s", fields[6].c_str() ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    mp_inv_log( "ui: vehicle info closed" );
}

/* DDA MP v4.0a-312: pick a carried watertight container for a liquid transfer.
 * Test hooks can force the uid or auto-pick the first suitable container. */
static std::string mp_pick_liquid_container( const itype_id &liquid_type )
{
    if( const char *test_uid = std::getenv( "DDA_MP_TEST_CONTAINER_UID" );
        test_uid != nullptr && test_uid[0] != '\0' ) {
        return test_uid;
    }
    item liquid( liquid_type );
    std::vector<std::string> uids;
    uilist menu;
    menu.text = _( "Fill which container?" );
    get_avatar().visit_items( [&]( const item_location &il ) {
        if( !il || !il->is_watertight_container() ) {
            return VisitResponse::NEXT;
        }
        const std::string uid = il->get_var( "mp_uid", std::string() );
        const int cap = il->get_remaining_capacity_for_liquid( liquid, false );
        if( uid.empty() || cap <= 0 ) {
            return VisitResponse::NEXT;
        }
        uids.push_back( uid );
        menu.addentry( static_cast<int>( uids.size() ) - 1, true, -1,
                       string_format( "%s (%d)", il->tname(), cap ) );
        return VisitResponse::NEXT;
    } );
    if( uids.empty() ) {
        if( std::getenv( "DDA_MP_TEST_CONTAINER_AUTO" ) == nullptr ) {
            popup( _( "You have no suitable container." ) );
        }
        return std::string();
    }
    if( const char *auto_pick = std::getenv( "DDA_MP_TEST_CONTAINER_AUTO" );
        auto_pick != nullptr && auto_pick[0] != '\0' ) {
        return uids.front();
    }
    menu.query();
    if( menu.ret < 0 || menu.ret >= static_cast<int>( uids.size() ) ) {
        return std::string();
    }
    return uids[menu.ret];
}

/* DDA MP v4.0a-318: the vehicle tile the client examine acted on. Driving
 * examines the current tile (vanilla); otherwise the first adjacent vehicle
 * tile, the same order ACTION_EXAMINE uses for vehicle_menu_here. */
static std::optional<tripoint_bub_ms> mp_vehicle_menu_tile()
{
    map &here = get_map();
    const tripoint_bub_ms base = get_avatar().pos_bub();
    if( get_avatar().controlling_vehicle ) {
        if( here.veh_at( base ) ) {
            return base;
        }
        return std::nullopt;
    }
    static const point offsets[] = {
        { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 },
        { 1, -1 }, { 1, 1 }, { -1, 1 }, { -1, -1 }
    };
    std::optional<tripoint_bub_ms> first_vehicle;
    for( const point &off : offsets ) {
        const tripoint_bub_ms p( base + tripoint_rel_ms( off.x, off.y, 0 ) );
        if( !here.inbounds( p ) ) {
            continue;
        }
        const optional_vpart_position vp = here.veh_at( p );
        if( !vp ) {
            continue;
        }
        // Prefer a workstation/faucet-style tile over an arbitrary frame,
        // since the netplay client has no direction prompt here.
        if( vp->avail_part_with_feature( "VEH_TOOLS" ) ||
            vp->avail_part_with_feature( "WORKBENCH" ) ) {
            return p;
        }
        if( !first_vehicle ) {
            first_vehicle = p;
        }
    }
    if( first_vehicle ) {
        return first_vehicle;
    }
    // Fallback for a vehicle part that is not a boardable tile underfoot.
    if( here.veh_at( base ) ) {
        return base;
    }
    return std::nullopt;
}

/* DDA MP v4.0a-320: the menu payload carries the tile the host built it for.
 * Client actions on that menu must use the same tile, not a re-scan. */
static bool mp_action_target_valid = false;
static point mp_action_target_off;
static std::optional<tripoint_bub_ms> mp_action_target()
{
    if( mp_action_target_valid ) {
        return get_avatar().pos_bub() +
               tripoint_rel_ms( mp_action_target_off.x, mp_action_target_off.y, 0 );
    }
    return mp_vehicle_menu_tile();
}

/* DDA MP v4.0a-325: does the latest streamed frame contain a vehicle part on
 * a tile next to the avatar? The client has no vehicle object there yet, so
 * ACTION_EXAMINE asks the host to pick and stream it. */
static bool mp_adjacent_vpart_known()
{
    map &here = get_map();
    const tripoint_bub_ms base = get_avatar().pos_bub();
    for( const mp_cached_vpart &v : mp_vparts_cache ) {
        const tripoint_bub_ms p = here.get_bub( v.pos );
        if( !here.inbounds( p ) ) {
            continue;
        }
        if( p == base ) {
            continue;
        }
        if( std::abs( p.x() - base.x() ) <= 1 && std::abs( p.y() - base.y() ) <= 1 ) {
            return true;
        }
    }
    return false;
}

/* DDA MP v4.0a-325: fallback for a streamed adjacent vehicle when map::veh_at
 * misses it (the mirror can straddle a submap boundary). */
static vehicle *mp_mirror_vehicle = nullptr;
static vehicle *mp_mirror_vehicle_at( const tripoint_bub_ms &p, int &part_idx )
{
    part_idx = -1;
    if( mp_mirror_vehicle == nullptr ) {
        return nullptr;
    }
    map &here = get_map();
    for( int i = 0; i < mp_mirror_vehicle->part_count(); ++i ) {
        const vehicle_part &pt = mp_mirror_vehicle->part( i );
        if( pt.removed ) {
            continue;
        }
        if( mp_mirror_vehicle->bub_part_pos( here, pt ) == p ) {
            part_idx = i;
            return mp_mirror_vehicle;
        }
    }
    return nullptr;
}

/* DDA MP v4.0a-381: open the stock vehicle screen (veh_interact) on the
 * mirrored vehicle. The legacy "Vehicle status"/"Vehicle parts" action rows
 * used to stream their own host uilists, which duplicated the native screen
 * reachable through examine. Returns false when no vehicle is known locally so
 * the caller can fall back to the host intent. */
static bool mp_open_native_vehicle_ui(
    const std::optional<tripoint_bub_ms> &mp_target = std::nullopt )
{
    const std::optional<tripoint_bub_ms> mp_pos =
        mp_target ? mp_target : mp_vehicle_menu_tile();
    if( !mp_pos ) {
        return false;
    }
    if( const char *dismiss = std::getenv( "DDA_MP_TEST_DISMISS_MENUS" );
        dismiss != nullptr && dismiss[0] != '\0' ) {
        mp_inv_log( "vehicle ui: native (test dismissed)" );
        return true;
    }
    if( const optional_vpart_position mp_vp = get_map().veh_at( *mp_pos ) ) {
        mp_inv_log( "vehicle ui: native" );
        g->exam_vehicle( mp_vp->vehicle(), mp_vp->mount_pos() );
        mp_inv_log( "vehicle ui: native closed" );
        return true;
    }
    int mp_part_idx = -1;
    if( vehicle *mp_mv = mp_mirror_vehicle_at( *mp_pos, mp_part_idx ) ) {
        mp_inv_log( "vehicle ui: native (mirror fallback)" );
        g->exam_vehicle( *mp_mv, mp_mv->part( mp_part_idx ).mount );
        mp_inv_log( "vehicle ui: native closed" );
        return true;
    }
    return false;
}

/* DDA MP v4.0a-315: native workbench menu on the client. Crafting still goes
 * through the existing craft/recraft intents to the host. */
static void mp_run_workbench()
{
    std::string wp_name = _( "workbench" );
    if( const std::optional<tripoint_bub_ms> wp_pos = mp_action_target() ) {
        if( const optional_vpart_position vp = get_map().veh_at( *wp_pos ) ) {
            const int idx = vp->vehicle().avail_part_with_feature( vp->mount_pos(), "WORKBENCH" );
            if( idx >= 0 ) {
                wp_name = vp->vehicle().part( idx ).name();
            }
        }
    }
    uilist menu;
    menu.text = string_format( pgettext( "furniture", "What to do at the %s?" ), wp_name );
    menu.addentry( 0, true, '1', _( "Craft items" ) );
    menu.addentry( 1, true, '2', _( "Recraft last recipe" ) );
    menu.addentry( 2, true, '3', _( "Craft as long as possible" ) );
    menu.addentry( 3, false, '4', _( "Work on craft or disassembly" ) );
    if( const char *test_wb = std::getenv( "DDA_MP_TEST_WORKBENCH" );
        test_wb != nullptr && test_wb[0] != '\0' ) {
        mp_inv_log( string_format( "workbench menu: %s", menu.text.c_str() ) );
        for( int i = 0; i < static_cast<int>( menu.entries.size() ); ++i ) {
            mp_inv_log( string_format( "workbench menu row %d enabled=%d text=%s",
                                       i, menu.entries[i].enabled ? 1 : 0,
                                       menu.entries[i].txt.c_str() ) );
        }
        return;
    }
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    if( menu.ret == 0 ) {
        mp_run_client_craft( false );
    } else if( menu.ret == 1 ) {
        netplay::client_send_intent( "recraft", 0, {}, std::string() );
    } else if( menu.ret == 2 ) {
        mp_run_client_craft( true );
    }
}

/* DDA MP v4.0a-319: native smart controller settings on the client. The host
 * applies the enabled flag to every SMART_ENGINE_CONTROLLER part and stores the
 * battery thresholds in the vehicle config. */
static void mp_send_smart_engine( bool enabled, int lo, int hi )
{
    netplay::client_send_intent( "vehicle_smart_engine", 0,
                                 { enabled ? 1 : 0, lo, hi } );
    mp_inv_log( string_format( "action: smart_engine enabled=%d lo=%d hi=%d",
                               enabled ? 1 : 0, lo, hi ) );
}

static void mp_run_smart_engine()
{
    const std::optional<tripoint_bub_ms> se_pos = mp_action_target();
    if( !se_pos ) {
        mp_inv_log( "smart_engine: no vehicle" );
        return;
    }
    const optional_vpart_position se_vp = get_map().veh_at( *se_pos );
    if( !se_vp ) {
        mp_inv_log( "smart_engine: no vehicle part" );
        return;
    }
    vehicle &se_veh = se_vp->vehicle();
    bool se_enabled = false;
    for( int i = 0; i < se_veh.part_count(); ++i ) {
        if( se_veh.part( i ).info().has_flag( "SMART_ENGINE_CONTROLLER" ) ) {
            se_enabled = se_veh.part( i ).enabled;
            break;
        }
    }
    int se_lo = 25;
    int se_hi = 90;
    if( se_veh.smart_controller_cfg ) {
        se_lo = se_veh.smart_controller_cfg->battery_lo;
        se_hi = se_veh.smart_controller_cfg->battery_hi;
    }
    if( const char *test_se = std::getenv( "DDA_MP_TEST_SMART_ENGINE" );
        test_se != nullptr && test_se[0] != '\0' ) {
        // Deterministic settings for the automated run; the native UI is
        // exercised by the screenshot/manual check.
        mp_send_smart_engine( true, 10, 70 );
        return;
    }
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        smart_controller_settings se_settings( se_enabled, se_lo, se_hi );
        smart_controller_ui settings( se_settings );
        settings.control();
    }
    mp_send_smart_engine( se_enabled, se_lo, se_hi );
}

/* DDA MP v4.0a-320: turret reload. The client picks a magazine/ammo with the
 * stock ammo selector on its mirror; the host validates that exact item by uid
 * and starts the vanilla reload activity on the session avatar. */
static void mp_send_turret_reload( const std::string &uid )
{
    netplay::client_send_intent( "vehicle_turret_reload", 0, {}, uid );
    mp_inv_log( "action: turret_reload uid=" + uid );
}

static void mp_run_turret_reload()
{
    const std::optional<tripoint_bub_ms> tr_pos = mp_action_target();
    if( !tr_pos ) {
        mp_inv_log( "turret_reload: no vehicle" );
        return;
    }
    mp_inv_log( string_format( "turret_reload: target %d,%d menu=%d",
                               tr_pos->x(), tr_pos->y(),
                               mp_action_target_valid ? 1 : 0 ) );
    const optional_vpart_position tr_vp = get_map().veh_at( *tr_pos );
    if( !tr_vp ) {
        mp_inv_log( "turret_reload: no vehicle part" );
        return;
    }
    turret_data turret = tr_vp->vehicle().turret_query( tr_vp->pos_abs() );
    if( !turret ) {
        mp_inv_log( "turret_reload: no turret" );
        return;
    }
    if( const char *test_tr = std::getenv( "DDA_MP_TEST_TURRET" );
        test_tr != nullptr && test_tr[0] != '\0' ) {
        // Automated run: take the first compatible carried ammo, including
        // ammo nested inside a worn container.
        bool sent = false;
        std::function<void( item_location )> walk = [&]( item_location loc ) {
            if( !loc || sent ) {
                return;
            }
            const std::string uid = loc->get_var( "mp_uid", std::string() );
            if( !uid.empty() && turret.base() &&
                turret.base()->can_reload_with( *loc, true ) ) {
                mp_send_turret_reload( uid );
                sent = true;
                return;
            }
            for( item *child : loc->get_contents().all_items_top() ) {
                if( child != nullptr ) {
                    walk( item_location( loc, child ) );
                }
            }
        };
        for( item_location &top : get_avatar().top_items_loc() ) {
            walk( top );
        }
        if( !sent ) {
            mp_inv_log( "turret_reload: no compatible ammo" );
        }
        return;
    }
    item::reload_option opt = get_avatar().select_ammo( turret.base(), true );
    if( !opt || !opt.ammo ) {
        mp_inv_log( "turret_reload: cancelled" );
        return;
    }
    const std::string uid = opt.ammo->get_var( "mp_uid", std::string() );
    if( uid.empty() ) {
        mp_inv_log( "turret_reload: ammo has no uid" );
        return;
    }
    mp_send_turret_reload( uid );
}

static void mp_send_turret_fire( int dx, int dy, int mode )
{
    netplay::client_send_intent( "vehicle_turret_fire", 0, { dx, dy, mode } );
    mp_inv_log( string_format( "action: turret_fire %d,%d mode=%d", dx, dy, mode ) );
}

static void mp_run_turret_aim( int mode = 0 )
{
    const std::optional<tripoint_bub_ms> ta_pos = mp_action_target();
    if( !ta_pos ) {
        mp_inv_log( "turret_aim: no vehicle" );
        return;
    }
    const optional_vpart_position ta_vp = get_map().veh_at( *ta_pos );
    if( !ta_vp ) {
        mp_inv_log( "turret_aim: no vehicle part" );
        return;
    }
    turret_data turret = ta_vp->vehicle().turret_query( ta_vp->pos_abs() );
    if( !turret ) {
        mp_inv_log( "turret_aim: no turret" );
        return;
    }
    if( turret.query() != turret_data::status::ready ) {
        mp_inv_log( "turret_aim: turret not ready" );
        return;
    }
    if( const char *test_ta = std::getenv( "DDA_MP_TEST_TURRET_AIM" );
        ( test_ta != nullptr && test_ta[0] != '\0' ) ||
        std::getenv( "DDA_MP_TEST_TURRET_AUTO" ) != nullptr ) {
        // Deterministic target for the automated run; the cursor path below
        // is the production one.
        mp_send_turret_fire( 3, 0, mode );
        return;
    }
    mp_fire_reach = false;
    mp_fire_turret = true;
    mp_fire_turret_mode = mode;
    mp_cursor = mp_cursor_mode::fire;
    mp_cursor_dx = 0;
    mp_cursor_dy = 0;
    mp_inv_log( string_format( "turret_aim: cursor from %d,%d mode=%d",
                               ta_pos->x(), ta_pos->y(), mode ) );
}

/* DDA MP v4.0a-282: the host-built vehicle interact menu. The host sends the
 * labels/descriptions/flags of its own build_interact_menu() and runs the
 * selected row for this session avatar. Entries that need a host-side modal
 * (examine vehicle, engine control, smart controller, turrets, tools, water,
 * workbench, ...) arrive disabled with an explanation. */
static void mp_run_vehicle_autopilot_menu()
{
    uilist menu;
    menu.title = _( "Choose action for the autopilot" );
    menu.addentry( 0, true, 'f', _( "Follow the player" ) );
    menu.addentry( 1, true, 's', _( "Stop autopilot" ) );
    menu.addentry( 2, true, 'c', _( "Toggle pre-collision system" ) );
    menu.addentry( 3, true, 'p', _( "Patrol (create a nearby patrol zone if needed)" ) );
    menu.query();
    if( menu.ret >= 0 ) {
        netplay::client_send_intent( "vehicle_autopilot", 0, { menu.ret } );
        mp_inv_log( string_format( "action: vehicle autopilot mode=%d", menu.ret ) );
    }
}

static void mp_run_vehicle_tool_attach( int part_idx )
{
    const std::optional<tripoint_bub_ms> t = mp_action_target();
    if( !t ) {
        mp_inv_log( "tool attach: no vehicle target" );
        return;
    }
    const optional_vpart_position vp = get_map().veh_at( *t );
    if( !vp ) {
        mp_inv_log( "tool attach: no vehicle mirror" );
        return;
    }
    vehicle &veh = vp->vehicle();
    if( part_idx < 0 || part_idx >= veh.part_count() ) {
        mp_inv_log( "tool attach: bad part index" );
        return;
    }
    vehicle_part &part = veh.part( part_idx );
    if( !part.info().toolkit_info ) {
        mp_inv_log( "tool attach: part is not a toolkit" );
        return;
    }
    std::set<itype_id> allowed = part.info().toolkit_info->allowed_types;
    for( const std::pair<const item, int> &pair : veh.prepare_tools( get_map(), part ) ) {
        allowed.erase( pair.first.typeId() );
    }
    item_location loc;
    if( std::getenv( "DDA_MP_TEST_TOOL_ATTACH" ) != nullptr ) {
        std::string allowed_names;
        for( const itype_id &tid : allowed ) {
            allowed_names += tid.str() + ",";
        }
        mp_inv_log( string_format( "tool attach: allowed=%d [%s] top=%d",
                                   static_cast<int>( allowed.size() ),
                                   allowed_names.c_str(),
                                   static_cast<int>( get_avatar().inv_dump().size() ) ) );
        // inv_dump() only lists top-level worn items; tools usually live in a
        // pocket, so search the whole carried tree and keep the real
        // item_location the native menu would have returned.
        get_avatar().visit_items( [&]( const item_location &cand ) {
            if( !cand ) {
                return VisitResponse::NEXT;
            }
            const std::string iuid = cand->get_var( "mp_uid", std::string() );
            if( allowed.count( cand->typeId() ) > 0 ) {
                mp_inv_log( string_format( "tool attach: candidate type=%s uid=%s",
                                           cand->typeId().str(), iuid.c_str() ) );
            }
            if( allowed.count( cand->typeId() ) > 0 && !iuid.empty() ) {
                loc = cand;
                return VisitResponse::ABORT;
            }
            return VisitResponse::NEXT;
        } );
    } else {
        loc = game_menus::inv::veh_tool_attach( get_avatar(), part.name(), allowed );
    }
    if( !loc ) {
        mp_inv_log( "tool attach: cancelled" );
        return;
    }
    const std::string uid = loc->get_var( "mp_uid", std::string() );
    if( uid.empty() ) {
        mp_inv_log( "tool attach: item has no mp_uid" );
        return;
    }
    const tripoint_bub_ms av = get_avatar().pos_bub();
    netplay::client_send_intent( "vehicle_tool_attach", 0,
                                 { part_idx, t->x() - av.x(), t->y() - av.y() }, uid );
    mp_inv_log( string_format( "action: tool attach part=%d uid=%s", part_idx, uid.c_str() ) );
}

static void mp_run_vehicle_menu( const std::string &payload )
{
    int generation = 0;
    uilist menu;
    menu.title = _( "Select an action" );
    menu.desc_enabled = true;
    menu.hilight_disabled = true;
    std::vector<std::string> client_actions;
    std::vector<std::string> actions;
    std::vector<int> keys;
    try {
        JsonValue jv = json_loader::from_string( payload );
        JsonObject jo = jv.get_object();
        generation = jo.get_int( "generation" );
        mp_action_target_valid = jo.has_int( "target_dx" ) && jo.has_int( "target_dy" );
        if( mp_action_target_valid ) {
            mp_action_target_off = point( jo.get_int( "target_dx" ),
                                         jo.get_int( "target_dy" ) );
        }
        int idx = 0;
        for( JsonObject e : jo.get_array( "entries" ) ) {
            const int mp_hotkey = e.has_int( "key" ) ? e.get_int( "key" ) : MENU_AUTOASSIGN;
            uilist_entry mp_entry( idx, e.get_bool( "enabled" ), mp_hotkey,
                                   e.get_string( "text" ), e.get_string( "desc" ) );
            // DDA MP v4.0a-313: restore the full host input_event so modified
            // and shifted bindings match the host exactly.
            if( e.has_int( "key_type" ) ) {
                input_event mp_ev{};
                mp_ev.type = static_cast<input_event_t>( e.get_int( "key_type" ) );
                const std::string mp_seq =
                    e.has_string( "key_seq" ) ? e.get_string( "key_seq" ) : std::string();
                std::stringstream mp_ss( mp_seq );
                std::string mp_part;
                while( std::getline( mp_ss, mp_part, ',' ) ) {
                    if( !mp_part.empty() ) {
                        mp_ev.sequence.push_back( std::atoi( mp_part.c_str() ) );
                    }
                }
                const int mp_mods = e.has_int( "key_mods" ) ? e.get_int( "key_mods" ) : 0;
                if( mp_mods & 1 ) {
                    mp_ev.modifiers.insert( keymod_t::ctrl );
                }
                if( mp_mods & 2 ) {
                    mp_ev.modifiers.insert( keymod_t::alt );
                }
                if( mp_mods & 4 ) {
                    mp_ev.modifiers.insert( keymod_t::shift );
                }
                if( !mp_ev.sequence.empty() ) {
                    mp_entry.hotkey = mp_ev;
                }
            }
            menu.addentry( mp_entry );
            keys.push_back( mp_hotkey );
            client_actions.push_back( e.has_string( "client_action" ) ?
                                      e.get_string( "client_action" ) : std::string() );
            actions.push_back( e.has_string( "action" ) ? e.get_string( "action" ) : std::string() );
            ++idx;
        }
    } catch( ... ) {
        mp_inv_log( "vehicle menu: bad payload" );
        return;
    }
    // Test hook: list the received rows and pick the requested actions from
    // DDA_MP_TEST_VEHICLE_MENU (comma separated hotkey-action ids). Used to
    // exercise the full host menu bridge without a human at the UI.
    if( const char *test_menu = std::getenv( "DDA_MP_TEST_VEHICLE_MENU" );
        test_menu != nullptr && test_menu[0] != '\0' ) {
        static int mp_test_pick = 0;
        std::vector<std::string> targets;
        std::stringstream ss( test_menu );
        std::string target;
        while( std::getline( ss, target, ',' ) ) {
            if( !target.empty() ) {
                targets.push_back( target );
            }
        }
        for( int i = 0; i < static_cast<int>( actions.size() ); ++i ) {
            const int mp_ev_key = menu.entries[i].hotkey ?
                                  menu.entries[i].hotkey->get_first_input() : -1;
            const int mp_ev_type = menu.entries[i].hotkey ?
                                   static_cast<int>( menu.entries[i].hotkey->type ) : -1;
            mp_inv_log( string_format( "vehicle menu row %d enabled=%d key=%d evkey=%d evtype=%d action=%s client=%s text=%s",
                                       i, menu.entries[i].enabled ? 1 : 0, keys[i],
                                       mp_ev_key, mp_ev_type,
                                       actions[i].c_str(),
                                       client_actions[i].c_str(),
                                       menu.entries[i].txt.c_str() ) );
        }
        if( mp_test_pick >= static_cast<int>( targets.size() ) ) {
            mp_inv_log( "vehicle menu test done" );
            return;
        }
        const std::string &wanted = targets[mp_test_pick];
        for( int i = 0; i < static_cast<int>( actions.size() ); ++i ) {
            bool mp_match = actions[i] == wanted || client_actions[i] == wanted;
            if( !mp_match && !wanted.empty() && wanted.back() == '*' ) {
                const std::string prefix = wanted.substr( 0, wanted.size() - 1 );
                mp_match = client_actions[i].rfind( prefix, 0 ) == 0;
            }
            if( !mp_match || !menu.entries[i].enabled ) {
                continue;
            }
            if( client_actions[i] == "examine_vehicle" ) {
                const std::optional<tripoint_bub_ms> mp_t = mp_action_target();
                int mp_idx = -1;
                if( !mp_t ||
                    ( !get_map().veh_at( *mp_t ) &&
                      mp_mirror_vehicle_at( *mp_t, mp_idx ) == nullptr ) ) {
                    mp_inv_log( "vehicle menu test: waiting for vehicle mirror" );
                    return;
                }
            }
            ++mp_test_pick;
            mp_inv_log( string_format( "vehicle menu test select action=%s idx=%d gen=%d",
                                       wanted.c_str(), i, generation ) );
            if( client_actions[i] == "parts" ) {
                netplay::client_send_intent( "vehicle_parts", 0, {} );
            } else if( client_actions[i] == "items" ) {
                netplay::client_send_client_action( ACTION_PICKUP );
            } else if( client_actions[i] == "engines" ) {
                netplay::client_send_intent( "vehicle_engine_menu", 0, {} );
            } else if( client_actions[i] == "faucet_fill" ) {
                const std::string uid = mp_pick_liquid_container( itype_id( "water" ) );
                if( !uid.empty() ) {
                    netplay::client_send_intent( "vehicle_faucet_fill", 0, {}, uid );
                }
            } else if( client_actions[i] == "lockpick" ) {
                netplay::client_send_intent( "vehicle_lockpick", 0, {} );
            } else if( client_actions[i] == "autopilot" ) {
                mp_run_vehicle_autopilot_menu();
            } else if( client_actions[i] == "workbench" ) {
                mp_run_workbench();
            } else if( client_actions[i] == "smart_engine" ) {
                mp_run_smart_engine();
            } else if( client_actions[i] == "turret_reload" ) {
                mp_run_turret_reload();
            } else if( client_actions[i] == "turret_aim" ) {
                mp_run_turret_aim( 0 );
            } else if( client_actions[i] == "turret_aim_all" ) {
                mp_run_turret_aim( 1 );
            } else if( client_actions[i] == "turret_aim_auto" ) {
                mp_run_turret_aim( 2 );
            } else if( client_actions[i].rfind( "activate_eoc:", 0 ) == 0 ) {
                const int eoc_idx = std::atoi( client_actions[i].substr( 13 ).c_str() );
                netplay::client_send_intent( "vehicle_activate_eoc", 0, { eoc_idx } );
                mp_inv_log( string_format( "action: activate_eoc %d", eoc_idx ) );
            } else if( client_actions[i] == "examine_vehicle" ) {
                if( const std::optional<tripoint_bub_ms> mp_veh_pos = mp_action_target() ) {
                    mp_inv_log( string_format( "action: examine_vehicle target %d,%d",
                                               mp_veh_pos->x(), mp_veh_pos->y() ) );
                    if( const optional_vpart_position mp_vp = get_map().veh_at( *mp_veh_pos ) ) {
                        mp_inv_log( "action: examine_vehicle -> native" );
                        g->exam_vehicle( mp_vp->vehicle(), mp_vp->mount_pos() );
                        mp_inv_log( "action: examine_vehicle closed" );
                    } else {
                        int mp_part_idx = -1;
                        if( vehicle *mp_mv = mp_mirror_vehicle_at( *mp_veh_pos, mp_part_idx ) ) {
                            mp_inv_log( "action: examine_vehicle -> native (mirror fallback)" );
                            g->exam_vehicle( *mp_mv, mp_mv->part( mp_part_idx ).mount );
                            mp_inv_log( "action: examine_vehicle closed" );
                        } else {
                            mp_inv_log( "action: examine_vehicle no part at target" );
                        }
                    }
                } else {
                    mp_inv_log( "action: examine_vehicle no vehicle" );
                }
            } else if( client_actions[i].rfind( "use_tool:", 0 ) == 0 ) {
                const std::string mp_tool = client_actions[i].substr( 9 );
                netplay::client_send_intent( "vehicle_use_tool", 0, {}, mp_tool );
                mp_inv_log( "action: use_tool " + mp_tool );
            } else if( client_actions[i].rfind( "tool_attach:", 0 ) == 0 ) {
                mp_run_vehicle_tool_attach(
                    std::atoi( client_actions[i].substr( 12 ).c_str() ) );
            } else {
                netplay::client_send_intent( "vehicle_menu_select", 0, { generation, i } );
            }
            return;
        }
        mp_inv_log( string_format( "vehicle menu test target not found: %s", wanted.c_str() ) );
        return;
    }
    if( const char *dismiss = std::getenv( "DDA_MP_TEST_DISMISS_MENUS" );
        dismiss != nullptr && dismiss[0] != '\0' ) {
        mp_inv_log( "vehicle menu received (test dismissed)" );
        return;
    }
    // The streamed rows are the host menu; no client-only extras are added so
    // the function set and row order stay identical.
    mp_inv_log( string_format( "vehicle menu open gen=%d rows=%d",
                               generation, static_cast<int>( menu.entries.size() ) ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    mp_inv_log( string_format( "vehicle menu close ret=%d", menu.ret ) );
    if( menu.ret >= 0 && menu.ret < static_cast<int>( client_actions.size() ) ) {
        const std::string &ca = client_actions[menu.ret];
        if( ca == "parts" ) {
            // DDA MP v4.0a-381: "parts" is the stock veh_interact screen; open
            // it natively instead of streaming a second host uilist.
            if( !mp_open_native_vehicle_ui( mp_action_target() ) ) {
                netplay::client_send_intent( "vehicle_parts", 0, {} );
            }
        } else if( ca == "items" ) {
            netplay::client_send_client_action( ACTION_PICKUP );
        } else if( ca == "engines" ) {
            netplay::client_send_intent( "vehicle_engine_menu", 0, {} );
        } else if( ca == "faucet_fill" ) {
            const std::string uid = mp_pick_liquid_container( itype_id( "water" ) );
            if( !uid.empty() ) {
                netplay::client_send_intent( "vehicle_faucet_fill", 0, {}, uid );
            }
        } else if( ca == "lockpick" ) {
            netplay::client_send_intent( "vehicle_lockpick", 0, {} );
        } else if( ca == "autopilot" ) {
            mp_run_vehicle_autopilot_menu();
        } else if( ca == "workbench" ) {
            mp_run_workbench();
        } else if( ca == "smart_engine" ) {
            mp_run_smart_engine();
        } else if( ca == "turret_reload" ) {
            mp_run_turret_reload();
        } else if( ca == "turret_aim" ) {
            mp_run_turret_aim( 0 );
        } else if( ca == "turret_aim_all" ) {
            mp_run_turret_aim( 1 );
        } else if( ca == "turret_aim_auto" ) {
            mp_run_turret_aim( 2 );
        } else if( ca.rfind( "activate_eoc:", 0 ) == 0 ) {
            const int eoc_idx = std::atoi( ca.substr( 13 ).c_str() );
            netplay::client_send_intent( "vehicle_activate_eoc", 0, { eoc_idx } );
            mp_inv_log( string_format( "action: activate_eoc %d", eoc_idx ) );
        } else if( ca == "examine_vehicle" ) {
            if( !mp_open_native_vehicle_ui( mp_action_target() ) ) {
                mp_inv_log( "action: examine_vehicle no vehicle" );
            }
        } else if( ca.rfind( "use_tool:", 0 ) == 0 ) {
            const std::string mp_tool = ca.substr( 9 );
            netplay::client_send_intent( "vehicle_use_tool", 0, {}, mp_tool );
            mp_inv_log( "action: use_tool " + mp_tool );
        } else if( ca.rfind( "tool_attach:", 0 ) == 0 ) {
            mp_run_vehicle_tool_attach( std::atoi( ca.substr( 12 ).c_str() ) );
        } else {
            netplay::client_send_intent( "vehicle_menu_select", 0, { generation, menu.ret } );
        }
    }
}

/* DDA MP v4.0a-287: engine configuration rows streamed by the host. */
static void mp_run_vehicle_engine_menu( const std::string &payload )
{
    int generation = 0;
    uilist menu;
    menu.title = _( "Toggle which?" );
    try {
        JsonValue jv = json_loader::from_string( payload );
        JsonObject jo = jv.get_object();
        generation = jo.get_int( "generation" );
        int idx = 0;
        for( JsonObject e : jo.get_array( "rows" ) ) {
            menu.addentry( uilist_entry( idx, e.get_bool( "enabled" ), MENU_AUTOASSIGN,
                                         e.get_string( "text" ) ) );
            ++idx;
        }
    } catch( ... ) {
        mp_inv_log( "vehicle engine menu: bad payload" );
        return;
    }
    if( const char *engine_test = std::getenv( "DDA_MP_TEST_VEHICLE_ENGINE" );
        engine_test != nullptr && engine_test[0] != '\0' ) {
        static bool mp_engine_test_done = false;
        for( int i = 0; i < static_cast<int>( menu.entries.size() ); ++i ) {
            mp_inv_log( string_format( "vehicle engine row %d enabled=%d text=%s",
                                       i, menu.entries[i].enabled ? 1 : 0,
                                       menu.entries[i].txt.c_str() ) );
        }
        if( !mp_engine_test_done ) {
            for( int i = 0; i < static_cast<int>( menu.entries.size() ); ++i ) {
                if( menu.entries[i].enabled ) {
                    mp_engine_test_done = true;
                    mp_inv_log( string_format( "vehicle engine test toggle idx=%d gen=%d",
                                               i, generation ) );
                    netplay::client_send_intent(
                        "vehicle_engine_toggle", 0, { generation, i } );
                    return;
                }
            }
        }
        mp_inv_log( "vehicle engine test done" );
        return;
    }
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    if( menu.ret >= 0 ) {
        netplay::client_send_intent( "vehicle_engine_toggle", 0,
                                     { generation, menu.ret } );
    }
}

/* DDA MP v4.0a-354: native zone manager over the host's regular-zone mirror.
 * The host sends its authoritative set with a generation hash; the client
 * edits it with the stock UI and sends the resulting set back for the host to
 * validate and apply. The host echoes the applied set once; that echo updates
 * the mirror without reopening the UI. */
static void mp_run_zones( const std::string &payload )
{
    const std::string::size_type sep = payload.find( '\x1f' );
    if( sep == std::string::npos ) {
        return;
    }
    const std::string source_hash = payload.substr( 0, sep );
    const std::string source_json = payload.substr( sep + 1 );
    zone_manager &zm = zone_manager::get_manager();
    zm.clear();
    try {
        JsonValue jv = json_loader::from_string( source_json );
        zm.deserialize( jv );
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "ui: zones parse error " ) + e.what() );
        return;
    }
    static bool mp_zones_await_echo = false;
    static int mp_zones_test_phase = 0;
    const bool zones_test = std::getenv( "DDA_MP_TEST_ZONES" ) != nullptr;
    const auto count_regular = [&zm]() {
        int n = 0;
        for( const zone_manager::ref_zone_data &ref : zm.get_zones() ) {
            const zone_data &z = ref.get();
            if( !z.get_is_vehicle() && !z.get_is_personal() ) {
                ++n;
            }
        }
        return n;
    };
    if( mp_zones_await_echo ) {
        mp_zones_await_echo = false;
        if( zones_test && mp_zones_test_phase == 1 ) {
            bool target = false;
            for( const zone_manager::ref_zone_data &ref : zm.get_zones() ) {
                const zone_data &z = ref.get();
                if( z.get_type() == zone_type_id( "VEHICLE_PATROL" ) &&
                    z.get_name() == "MP Autopilot Patrol" ) {
                    target = true;
                    break;
                }
            }
            mp_inv_log( string_format( "ui: zones test mirror entries=%d target=%d",
                                       count_regular(), target ? 1 : 0 ) );
            netplay::client_send_intent( "test_zones_verify", 0, {} );
            mp_zones_test_phase = 2;
        } else {
            mp_inv_log( string_format( "ui: zones sync entries=%d", count_regular() ) );
        }
        return;
    }
    if( zones_test && mp_zones_test_phase == 0 ) {
        const int before = count_regular();
        const tripoint_abs_ms center = get_avatar().pos_abs();
        zm.add( "MP Autopilot Patrol", zone_type_id( "VEHICLE_PATROL" ),
                your_fac, false, true,
                center + tripoint_rel_ms( -1, -1, 0 ),
                center + tripoint_rel_ms( 1, 1, 0 ), nullptr, true );
        mp_inv_log( string_format( "ui: zones test add before=%d after=%d",
                                   before, count_regular() ) );
        std::vector<zone_data> out;
        for( const zone_manager::ref_zone_data &ref : zm.get_zones() ) {
            const zone_data &z = ref.get();
            if( !z.get_is_vehicle() && !z.get_is_personal() ) {
                out.push_back( z );
            }
        }
        std::ostringstream os;
        {
            JsonOut js( os );
            js.write( out );
        }
        netplay::client_send_intent( "zones_commit", 0, {},
                                     source_hash + '\x1f' + os.str() );
        mp_inv_log( "ui: zones test commit" );
        mp_zones_test_phase = 1;
        mp_zones_await_echo = true;
        return;
    }
    mp_inv_log( string_format( "ui: zones open entries=%d", count_regular() ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        zone_manager_ui::display_zone_manager();
    }
    std::vector<zone_data> out;
    for( const zone_manager::ref_zone_data &ref : zm.get_zones() ) {
        const zone_data &z = ref.get();
        if( !z.get_is_vehicle() && !z.get_is_personal() ) {
            out.push_back( z );
        }
    }
    std::ostringstream os;
    {
        JsonOut js( os );
        js.write( out );
    }
    const std::string updated = os.str();
    mp_inv_log( string_format( "ui: zones closed entries=%d changed=%d",
                               static_cast<int>( out.size() ),
                               updated == source_json ? 0 : 1 ) );
    if( updated != source_json ) {
        netplay::client_send_intent( "zones_commit", 0, {},
                                     source_hash + '\x1f' + updated );
        mp_inv_log( "action: zones commit" );
        mp_zones_await_echo = true;
    }
}


/* DDA MP v4.0a-204: damaged vehicle parts; selecting one starts the engine's
 * repair activity on the host. */
static void mp_run_vehicle_parts( const std::string &payload )
{
    struct part_row {
        int index = 0;
        std::string name;
        int damage = 0;
        bool repairable = true;
    };
    std::vector<part_row> rows;
    std::string::size_type pos = 0;
    while( pos <= payload.size() ) {
        const std::string::size_type sep = payload.find( '\x1f', pos );
        const std::string item = payload.substr( pos, sep == std::string::npos
                                                  ? std::string::npos : sep - pos );
        std::vector<std::string> fields;
        std::string::size_type fpos = 0;
        while( fpos <= item.size() ) {
            const std::string::size_type fsep = item.find( '\x1e', fpos );
            fields.push_back( item.substr( fpos, fsep == std::string::npos
                                           ? std::string::npos : fsep - fpos ) );
            if( fsep == std::string::npos ) {
                break;
            }
            fpos = fsep + 1;
        }
        if( fields.size() >= 4 ) {
            const vpart_id id( fields[1] );
            rows.push_back( { std::atoi( fields[0].c_str() ),
                              id.is_valid() ? id.obj().name() : fields[1],
                              std::atoi( fields[2].c_str() ),
                              fields[3] != "0" } );
        }
        if( sep == std::string::npos ) {
            break;
        }
        pos = sep + 1;
    }
    if( rows.empty() ) {
        return;
    }
    uilist menu;
    menu.title = netplay::fork_text( "Vehicle parts" );
    menu.text = netplay::fork_text( "Select a damaged part to repair." );
    for( const part_row &row : rows ) {
        const std::string label = string_format(
                                      netplay::fork_text( "%s (damage %d)" ),
                                      row.name, row.damage );
        menu.addentry( label );
        if( !row.repairable ) {
            menu.entries.back().enabled = false;
            menu.entries.back().text_color = c_dark_gray;
        }
        mp_inv_log( "vehicle part: " + label );
    }
    menu.addentry( netplay::fork_text( "Close" ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    if( menu.ret >= 0 && menu.ret < static_cast<int>( rows.size() ) ) {
        netplay::client_send_intent( "vehicle_repair", 0, { rows[menu.ret].index } );
        mp_inv_log( string_format( "action: vehicle_repair index=%d",
                                   rows[menu.ret].index ) );
    }
}


/* DDA MP v4.0a-199: training intensity/duration chosen on the client; the host
 * runs the engine workout actor without its own menus. */
static void mp_run_workout()
{
    uilist menu;
    menu.title = netplay::fork_text( "Workout" );
    menu.text = netplay::fork_text( "Choose training intensity:" );
    menu.addentry( netplay::fork_text( "Light" ) );
    menu.addentry( netplay::fork_text( "Moderate" ) );
    menu.addentry( netplay::fork_text( "Active" ) );
    menu.addentry( netplay::fork_text( "High" ) );
    menu.addentry( netplay::fork_text( "Close" ) );
    {
        ui_adaptor blocker( ui_adaptor::disable_uis_below{} );
        menu.query();
    }
    if( menu.ret < 0 || menu.ret > 3 ) {
        return;
    }
    int minutes = 0;
    if( !query_int( minutes, false,
                    netplay::fork_text( "Train for how long (minutes): " ) ) ||
        minutes <= 0 ) {
        return;
    }
    netplay::client_send_intent( "workout", 0, { menu.ret + 1, minutes } );
    mp_inv_log( string_format( "action: workout intensity=%d minutes=%d",
                               menu.ret + 1, minutes ) );
}

/* DDA MP v4.0a-269: ^ while driving opens the host-style vehicle menu on the
 * client. Shared by the normal action path and the headless test hook. */
static void mp_client_vehicle_control( int act )
{
    // `controlling_vehicle` in the latest snapshot is the authoritative host
    // state. The old check also required a streamed vpart next to the avatar;
    // when the parts cache was not filled yet, the second ^ skipped the menu
    // and sent "take control", which the host answered by releasing the
    // vehicle.
    if( !get_avatar().controlling_vehicle ) {
        // First ^ takes control like the host; the menu is the second ^ while
        // driving, mirroring game::control_vehicle. Mark it locally at once so
        // a fast second ^ requests the menu instead of sending "take control"
        // again, which the host would answer by releasing the vehicle.
        get_avatar().controlling_vehicle = true;
        netplay::client_send_client_action( act );
        return;
    }
    // DDA MP v4.0a-282: the host builds its own vehicle::build_interact_menu()
    // for this session avatar and streams the rows; selecting one runs that
    // exact callback on the host.
    netplay::client_send_intent( "vehicle_menu", 0, {} );
    mp_inv_log( "action: vehicle_menu request" );
}

/* DDA MP v4.0a-80: runs one action id chosen in the client's action menu.
 * Local UIs run on the client; every other order travels to the host. */
static void mp_client_dispatch_action( int act, const std::string &inv_text,
                                       const std::string &char_json )
{
    if( act <= 0 ) {
        return;
    }
    if( act == MP_ACTION_HELP_NEARBY ) {
        // DDA MP v4.0a-174/175: the host finds the busy player next to us; a
        // second press asks for confirmation first, like cancelling an activity.
        if( mp_client_helping &&
            !query_yn( netplay::fork_text( "Stop helping?" ) ) ) {
            return;
        }
        netplay::client_send_intent( "help", 0, {} );
        mp_client_helping = !mp_client_helping;
        return;
    }
    if( act == MP_ACTION_VEHICLE_INFO || act == MP_ACTION_VEHICLE_PARTS ) {
        // DDA MP v4.0a-381: these two client-only action-menu rows streamed a
        // dedicated host uilist (status / damaged parts) even though the stock
        // veh_interact screen already covers both. Open the native screen on
        // the mirror instead; only fall back to the host list when no vehicle
        // is locally known (e.g. the first snapshot has not arrived yet).
        if( mp_open_native_vehicle_ui() ) {
            mp_inv_log( act == MP_ACTION_VEHICLE_INFO
                        ? "action: vehicle_info native"
                        : "action: vehicle_parts native" );
            return;
        }
        netplay::client_send_intent( act == MP_ACTION_VEHICLE_INFO
                                     ? "vehicle_info" : "vehicle_parts", 0, {} );
        mp_inv_log( act == MP_ACTION_VEHICLE_INFO
                    ? "action: vehicle_info fallback"
                    : "action: vehicle_parts fallback" );
        return;
    }
    if( act == MP_ACTION_VEHICLE_REFUEL ) {
        // No client uilist is involved: the host picks a compatible carried
        // fuel item and refuels directly, so this stays a plain intent.
        netplay::client_send_intent( "vehicle_refuel", 0, {} );
        mp_inv_log( "action: vehicle_refuel" );
        return;
    }
    switch( static_cast<action_id>( act ) ) {
        case ACTION_CONTROL_VEHICLE:
            mp_client_vehicle_control( act );
            break;
        case ACTION_INVENTORY:
        case ACTION_ADVANCEDINV:
            // DDA MP v4.1: the inventory comes from the mirror, not from a
            // streamed listing, so no packet has to be present to open it.
            mp_run_host_inventory( std::string() );
            break;
        case ACTION_PL_INFO:
            mp_run_character_info( char_json );
            break;
        case ACTION_MORALE:
            // DDA MP v4.0a-182: read-only morale breakdown from the avatar
            // mirror; no host state is touched.
            if( !mp_native_avatar_ready ) {
                mp_inv_log( "ui: status mirror not ready" );
                break;
            }
            mp_inv_log( "ui: morale open" );
            get_avatar().disp_morale();
            mp_inv_log( "ui: morale closed" );
            break;
        case ACTION_BODYSTATUS:
            // Read-only bodypart graph from the mirror (health, effects).
            if( !mp_native_avatar_ready ) {
                mp_inv_log( "ui: status mirror not ready" );
                break;
            }
            mp_inv_log( "ui: bodygraph open" );
            display_bodygraph( get_avatar() );
            mp_inv_log( "ui: bodygraph closed" );
            break;
        case ACTION_MEDICAL:
            // DDA MP v4.0a-183: the medical window is shown read-only; the
            // treatment actions belong to the host and would only change the
            // local mirror.
            if( !mp_native_avatar_ready ) {
                mp_inv_log( "ui: status mirror not ready" );
                break;
            }
            mp_inv_log( "ui: medical open (read-only)" );
            get_avatar().disp_medical( true );
            mp_inv_log( "ui: medical closed" );
            break;
        case ACTION_FACTIONS:
            // DDA MP v4.0a-186: the faction list is global game data and the
            // mirror carries the reputation; the screen is read-only.
            if( mp_native_avatar_ready ) {
                mp_inv_log( "ui: factions open" );
                g->faction_manager_ptr->display();
                mp_inv_log( "ui: factions closed" );
            }
            break;
        case ACTION_SKY:
            // DDA MP v4.0a-186: time/weather are streamed with the snapshots,
            // so the sky window can run locally.
            if( mp_native_avatar_ready ) {
                mp_inv_log( "ui: sky open" );
                ui::omap::display_visible_weather();
                mp_inv_log( "ui: sky closed" );
            }
            break;
        case ACTION_MAP:
            // DDA MP v4.0a-243: the stock overmap screen over the seen block
            // streamed by the host (terrain, vehicles and notes).
            if( mp_native_avatar_ready ) {
                mp_inv_log( "ui: overmap open" );
                ui::omap::display();
                mp_inv_log( "ui: overmap closed" );
            }
            break;
        case ACTION_ZONES:
            // DDA MP v4.0a-207: read-only zone list.
            netplay::client_send_intent( "zones", 0, {} );
            mp_inv_log( "action: zones" );
            break;
        case ACTION_LOOK:
            // DDA MP v4.0a-379: x opens the real look-around screen. The main
            // ui adaptor is installed for its lifetime so the stock panel,
            // item/creature info and tileset cursor run on the client mirror.
            mp_run_client_look_around();
            break;
        case ACTION_PEEK:
        case ACTION_LIST_ITEMS:
            // Peek/travel are host-authoritative and list-items uses the same
            // local cursor until the native look screen owns them.
            mp_cursor = mp_cursor_mode::look;
            mp_cursor_dx = 0;
            mp_cursor_dy = 0;
            mp_view_dz = 0;
            break;
        case ACTION_EXAMINE:
        case ACTION_EXAMINE_AND_PICKUP: {
            // DDA MP v4.0a-331: parity with game::examine(). While driving,
            // examine the current tile; otherwise show choose_adjacent_highlight
            // with its message and highlighted tiles, then send the chosen
            // direction to the host. The host builds the vehicle interact menu
            // for a vehicle tile and runs iexamine for terrain/furniture.
            const bool mp_ex_with_pickup = act == ACTION_EXAMINE_AND_PICKUP;
            if( mp_native_avatar_ready ) {
                if( get_avatar().controlling_vehicle &&
                    get_map().veh_at( get_avatar().pos_bub() ) ) {
                    netplay::client_send_intent( "examine_at", 0, { 0, 0 },
                                                 mp_ex_with_pickup ? "pickup" : "" );
                    mp_inv_log( "action: examine current (driving)" );
                    break;
                }
                mp_start_examine_prompt( mp_ex_with_pickup );
                break;
            }
            // Fallback for the pre-native path: let the host auto-target the
            // nearest examinable tile.
            netplay::client_send_client_action( act );
            break;
        }

        case ACTION_CRAFT:
            mp_run_client_craft( false );
            break;
        case ACTION_LONGCRAFT:
            mp_run_client_craft( true );
            break;
        case ACTION_RECRAFT:
            netplay::client_send_intent( "recraft", 0, {}, std::string() );
            break;
        case ACTION_FIRE:
        case ACTION_FIRE_BURST:
            mp_begin_client_fire();
            break;
        case ACTION_THROW:
            mp_run_throw_select( inv_text );
            break;
        case ACTION_THROW_WIELDED: {
            const item_location wielded = get_avatar().get_wielded_item();
            if( wielded ) {
                const std::string uid = wielded->get_var( "mp_uid", std::string() );
                if( !uid.empty() ) {
                    mp_start_client_throw( *wielded, uid );
                }
            }
            break;
        }
        case ACTION_CHAT:
            mp_run_client_chat();
            break;
        case ACTION_COMPARE:
            // DDA MP v4.0a-185: item comparison is read-only; run it on the
            // mirror instead of opening the generic inventory.
            if( mp_native_avatar_ready ) {
                game_menus::inv::compare( std::nullopt );
            }
            break;
        case ACTION_MISSIONS:
            // DDA MP v4.0a-342: native mission_ui over streamed mission
            // objects; the journal remains available as a diag fallback.
            if( const char *journal = std::getenv( "DDA_MP_USE_MISSION_JOURNAL" );
                journal != nullptr && journal[0] != '\0' ) {
                netplay::client_send_intent( "mission_journal", 0, {} );
                mp_inv_log( "missions: journal requested" );
            } else {
                netplay::client_send_intent( "mission_ui", 0, {} );
                mp_inv_log( "missions: native requested" );
            }
            break;
        case ACTION_DIARY:
            // DDA MP v4.0a-210: session-local diary on the client mirror.
            if( mp_native_avatar_ready ) {
                if( !mp_session_diary ) {
                    mp_session_diary = std::make_unique<diary>();
                }
                mp_inv_log( "ui: diary open" );
                diary::show_diary_ui( mp_session_diary.get() );
                mp_inv_log( "ui: diary closed" );
            }
            break;
        case ACTION_BIONICS:
            // DDA MP v4.0a-196: read-only bionic list on the mirror.
            mp_run_bionics();
            break;
        case ACTION_MUTATIONS:
            // DDA MP v4.0a-196: read-only mutation list on the mirror.
            mp_run_mutations();
            break;
        case ACTION_WORKOUT:
            // DDA MP v4.0a-199: client picks intensity/duration, host trains.
            mp_run_workout();
            break;
        case ACTION_SUICIDE:
            mp_run_suicide();
            break;
        case ACTION_HAUL:
            // DDA MP v4.0a-196: haul orders run on the host for this avatar.
            mp_run_haul();
            break;
        case ACTION_GRAB:
            // DDA MP v4.0a-205: pick a direction, host grabs/releases.
            mp_run_grab();
            break;
        case ACTION_HAUL_TOGGLE:
            netplay::client_send_intent( "haul_toggle", 0, {} );
            mp_inv_log( "action: haul_toggle" );
            break;
        case ACTION_PICK_STYLE:
            // DDA MP v4.0a-187: pick the style on the mirror, then tell the
            // host to apply it to the session avatar.
            if( mp_native_avatar_ready ) {
                avatar &you = get_avatar();
                mp_inv_log( "ui: style open" );
                if( you.martial_arts_data->pick_style( you ) ) {
                    const matype_id style = you.martial_arts_data->selected_style();
                    if( !style.is_null() ) {
                        netplay::client_send_intent( "pick_style", 0, {}, style.str() );
                        mp_inv_log( "action: pick_style " + style.str() );
                    }
                }
            }
            break;
        case ACTION_SELECT_DEFAULT_AMMO:
            // DDA MP v4.0a-187: choose the ammo from the mirror inventory and
            // send its stable uid; the host stores the preference on its item.
            if( mp_native_avatar_ready ) {
                avatar &you = get_avatar();
                item_location weapon = you.get_wielded_item();
                if( weapon && weapon->is_gun() ) {
                    item::reload_option opt = you.select_ammo( weapon, false );
                    if( opt ) {
                        const std::string uid = opt.ammo->get_var( "mp_uid", std::string() );
                        if( !uid.empty() ) {
                            netplay::client_send_intent( "default_ammo", 0, {}, uid );
                            mp_inv_log( "action: default_ammo " + uid );
                        }
                    }
                }
            }
            break;
        // DDA MP v4.0a-133/181: the item-action hotkeys open the inventory; the
        // row menu exposes drop/eat/wear/read/wield/use/reload/disassemble for
        // the chosen item. The same route serves the action-menu entries that
        // have no separate UI on the host.
        case ACTION_OPEN_MOVEMENT:
            mp_run_movement_mode();
            break;
        case ACTION_DIR_DROP:
            mp_run_dir_drop();
            break;
        case ACTION_SORT_ARMOR:
            mp_run_sort_armor();
            break;
        case ACTION_DROP:
        case ACTION_EAT:
        case ACTION_TAKE_OFF:
        case ACTION_READ:
        case ACTION_USE:
        case ACTION_RELOAD_ITEM:
        case ACTION_RELOAD_WEAPON:
        case ACTION_RELOAD_WIELDED:
        case ACTION_DISASSEMBLE:
        case ACTION_INSERT_ITEM:
        case ACTION_UNLOAD_CONTAINER:
        case ACTION_OPEN_CONSUME:
        case ACTION_UNLOAD:
        case ACTION_ORGANIZE:
        case ACTION_ITEMACTION:
            mp_run_host_inventory( inv_text );
            break;
        case ACTION_WIELD:
            // DDA MP v4.0a-235: the host's "Wield what?" list, not the whole
            // inventory with its row menu.
            mp_run_equip_select( 'w', _( "Wield what?" ),
                                 _( "Choose an item to wield" ) );
            break;
        case ACTION_WEAR:
            // DDA MP v4.0a-235: the host's "Wear what?" list.
            mp_run_equip_select( 'W', _( "Wear what?" ),
                                 _( "Choose an item to wear" ) );
            break;
        case ACTION_CAST_SPELL:
            mp_run_spellbook( false );
            break;
        case ACTION_RECAST_SPELL:
            mp_run_spellbook( true );
            break;
        case ACTION_USE_WIELDED:
            // DDA MP v4.0a-212: same host path as the inventory "apply" key.
            mp_wielded_uid_command( 'a', "use_wielded" );
            break;
        case ACTION_MEND:
            // DDA MP v4.0a-212: mend the wielded item through the host.
            mp_wielded_uid_command( 'm', "mend" );
            break;
        case ACTION_AUTOATTACK:
            // DDA MP v4.0a-212: the host picks and attacks a target.
            netplay::client_send_intent( "autoattack", 0, {} );
            mp_inv_log( "action: autoattack" );
            break;

        case ACTION_ZOOM_IN:
            // DDA MP v4.0a-241: do not mark the game's main UI adaptor for a
            // resize: it would recreate the standard terrain window around the
            // streamed frame and paint over the client's own geometry. The
            // per-frame zoom block re-places the client window itself.
            g->zoom_in();
            break;
        case ACTION_ZOOM_OUT:
            g->zoom_out();
            break;

        case ACTION_HELP: {
            ui_adaptor mp_ui_blocker( ui_adaptor::disable_uis_below{} );
            help_window hw;
            hw.show();
            break;
        }
        case ACTION_KEYBINDINGS: {
            // The host's input_context opens this menu itself when its key is
            // pressed; the client resolves the same key through the default
            // context, so open the very same menu locally.
            input_context kb_ctxt = get_default_mode_input_context();
            kb_ctxt.display_menu();
            break;
        }
        case ACTION_MESSAGES:
            // DDA MP v4.0a-170: the journal is mirrored into the game's message
            // list on the client, so show it here instead of messaging the host
            // (which used to open the HOST's log).
            Messages::display_messages();
            break;
        case ACTION_BUTCHER: {
            // DDA MP v4.0a-244: the host's butcher menu lists the corpses on
            // the avatar's tile. Show the same list from the mirror and send
            // the chosen row; a single corpse goes straight to the host.
            map &mp_bh = get_map();
            const tripoint_bub_ms mp_bp = get_avatar().pos_bub();
            std::vector<std::string> mp_corpses;
            if( mp_bh.inbounds( mp_bp ) ) {
                for( const item &it : mp_bh.i_at( mp_bp ) ) {
                    if( it.is_corpse() ) {
                        mp_corpses.push_back( it.tname() );
                    }
                }
            }
            int mp_pick = 0;
            if( mp_corpses.size() > 1 ) {
                uilist mp_menu;
                mp_menu.text = _( "Butcher what?" );
                for( std::size_t i = 0; i < mp_corpses.size(); i++ ) {
                    mp_menu.addentry( static_cast<int>( i ), true, -1, mp_corpses[i] );
                }
                mp_menu.query();
                if( mp_menu.ret < 0 ) {
                    break;
                }
                mp_pick = mp_menu.ret;
            }
            netplay::client_send_intent( "butcher", 0, { 0, 0, mp_pick } );
            break;
        }
        case ACTION_SMASH:
            // DDA MP v4.0a-386: run the host's own "Smash where?" prompt on
            // the client mirror (same popup, direction keys and mouse tile
            // selection) and forward the chosen offset as a smash intent.
            mp_run_native_smash();
            break;
        case ACTION_CONSTRUCT:
            // DDA MP v4.0a-171: pick the construction and the direction on the
            // client; the host validates and starts it.
            mp_run_client_construct();
            break;
        default:
            netplay::client_send_client_action( act );
            break;
    }
}

/* DDA MP v4.0a-337: vanilla-style suggested actions, computed from the
 * client's own mirror (doors, vehicles, hostiles, movement mode, butcher
 * target...). */
static std::vector<action_id> mp_client_suggested_actions()
{
    std::vector<action_id> out;
    if( !mp_native_avatar_ready ) {
        return out;
    }
    std::map<action_id, int> weightings;
    Character &pc = get_avatar();
    map &here = get_map();
    if( !pc.get_hostile_creatures( MAX_VIEW_DISTANCE ).empty() ) {
        if( !pc.controlling_vehicle ) {
            weightings[ACTION_CYCLE_MOVE] = 400;
            weightings[ACTION_CYCLE_MOVE_REVERSE] = 400;
        }
        const item_location weapon = pc.get_wielded_item();
        if( weapon && ( weapon->is_gun() || weapon->has_flag( flag_REACH_ATTACK ) ) ) {
            weightings[ACTION_FIRE] = 350;
        }
    }
    if( pc.is_running() ) {
        weightings[ACTION_TOGGLE_RUN] = 300;
    }
    if( pc.is_crouching() ) {
        weightings[ACTION_TOGGLE_CROUCH] = 300;
    }
    if( pc.is_prone() ) {
        weightings[ACTION_TOGGLE_PRONE] = 300;
    }
    if( here.veh_at( pc.pos_bub() ) ) {
        weightings[ACTION_CONTROL_VEHICLE] = 300;
    }
    for( const tripoint_bub_ms &p : here.points_in_radius( pc.pos_bub(), 1 ) ) {
        if( p != pc.pos_bub() ) {
            if( can_interact_at( ACTION_OPEN, here, p ) ) {
                weightings[ACTION_OPEN] = 200;
            }
            if( can_interact_at( ACTION_CLOSE, here, p ) ) {
                weightings[ACTION_CLOSE] = 200;
            }
            if( can_interact_at( ACTION_EXAMINE, here, p ) ) {
                weightings[ACTION_EXAMINE] = 200;
            }
        } else {
            if( can_interact_at( ACTION_BUTCHER, here, p ) ) {
                weightings[ACTION_BUTCHER] = 200;
            }
            if( can_interact_at( ACTION_MOVE_UP, here, p ) ) {
                weightings[ACTION_MOVE_UP] = 200;
            }
            if( can_interact_at( ACTION_MOVE_DOWN, here, p ) ) {
                weightings[ACTION_MOVE_DOWN] = 200;
            }
        }
    }
    if( pc.hauling ) {
        weightings[ACTION_HAUL_TOGGLE] = 300;
    }
    std::vector<std::pair<action_id, int>> sorted( weightings.begin(), weightings.end() );
    std::sort( sorted.begin(), sorted.end(), []( const auto &a, const auto &b ) {
        if( a.second != b.second ) {
            return a.second > b.second;
        }
        return static_cast<int>( a.first ) < static_cast<int>( b.first );
    } );
    for( const auto &entry : sorted ) {
        if( entry.second >= 200 ) {
            out.push_back( entry.first );
        }
    }
    return out;
}

/* DDA MP v4.0a-72: the client's own action menu. Same categories and entries
 * as the host's handle_action_menu, minus the save/load/debug entries that
 * cannot apply to a remote session. The chosen action id travels to the host,
 * which applies it to the session avatar exactly like a host keypress would
 * apply it to the host player. */
static int mp_client_action_menu()
{
    const input_context ctxt = get_default_mode_input_context();
    std::string category = "back";
    const std::vector<action_id> mp_suggested = mp_client_suggested_actions();

#define MP_REGISTER_ACTION( name ) entries.emplace_back( name, true, \
        hotkey_for_action( name, /*maximum_modifier_count=*/1 ), \
        ctxt.get_action_name( action_ident( name ) ) );
#define MP_REGISTER_CATEGORY( text ) categories_by_int[last_category] = text; \
    catgname = text; \
    catgname += "\xE2\x80\xA6"; \
    entries.emplace_back( last_category, true, -1, catgname ); \
    last_category++;

    while( true ) {
        std::vector<uilist_entry> entries;
        std::map<int, std::string> categories_by_int;
        int last_category = NUM_ACTIONS + 1;
        std::string catgname;

        if( category == "back" ) {
            for( const action_id mp_act : mp_suggested ) {
                MP_REGISTER_ACTION( mp_act );
            }
            MP_REGISTER_CATEGORY( _( "Look" ) );
            MP_REGISTER_CATEGORY( _( "Interact" ) );
            MP_REGISTER_CATEGORY( _( "Inventory" ) );
            MP_REGISTER_CATEGORY( _( "Combat" ) );
            MP_REGISTER_CATEGORY( _( "Craft" ) );
            MP_REGISTER_CATEGORY( _( "Info" ) );
            MP_REGISTER_CATEGORY( _( "Misc" ) );
            MP_REGISTER_ACTION( ACTION_HELP );
            if( !entries.empty() ) {
                entries.back().txt += "\xE2\x80\xA6"; // help _is_a menu
            }
        } else if( category == _( "Look" ) ) {
            MP_REGISTER_ACTION( ACTION_LOOK );
            MP_REGISTER_ACTION( ACTION_PEEK );
            MP_REGISTER_ACTION( ACTION_LIST_ITEMS );
            // DDA MP v4.0a-186: sky/time and the local overmap view run from
            // streamed data. Zones still need host-side zone data; hide.
            MP_REGISTER_ACTION( ACTION_SKY );
            MP_REGISTER_ACTION( ACTION_MAP );
            // DDA MP v4.0a-207: read-only zone list from the host.
            MP_REGISTER_ACTION( ACTION_ZONES );
        } else if( category == _( "Interact" ) ) {
            MP_REGISTER_ACTION( ACTION_EXAMINE );
            MP_REGISTER_ACTION( ACTION_EXAMINE_AND_PICKUP );
            MP_REGISTER_ACTION( ACTION_SMASH );
            MP_REGISTER_ACTION( ACTION_MOVE_DOWN );
            MP_REGISTER_ACTION( ACTION_MOVE_UP );
            MP_REGISTER_ACTION( ACTION_OPEN );
            MP_REGISTER_ACTION( ACTION_CLOSE );
            MP_REGISTER_ACTION( ACTION_CHAT );
            MP_REGISTER_ACTION( ACTION_PICKUP );
            MP_REGISTER_ACTION( ACTION_PICKUP_ALL );
            // DDA MP v4.0a-205: grab state is per-character now; furniture
            // dragging runs through the engine activity for session avatars.
            MP_REGISTER_ACTION( ACTION_GRAB );
            MP_REGISTER_ACTION( ACTION_HAUL );
            MP_REGISTER_ACTION( ACTION_HAUL_TOGGLE );
            MP_REGISTER_ACTION( ACTION_BUTCHER );
            MP_REGISTER_ACTION( ACTION_LOOT );
        } else if( category == _( "Inventory" ) ) {
            MP_REGISTER_ACTION( ACTION_INVENTORY );
            MP_REGISTER_ACTION( ACTION_ADVANCEDINV );
            // DDA MP v4.0a-181/209: comparison is read-only on the mirror;
            // armor sorting runs on the mirror and sends the new order;
            // organize opens the mirror inventory (letters via '='), and
            // directional drop has its own direction + multidrop flow.
            MP_REGISTER_ACTION( ACTION_COMPARE );
            MP_REGISTER_ACTION( ACTION_SORT_ARMOR );
            MP_REGISTER_ACTION( ACTION_DIR_DROP );
            MP_REGISTER_ACTION( ACTION_ORGANIZE );
            MP_REGISTER_ACTION( ACTION_INSERT_ITEM );
            MP_REGISTER_ACTION( ACTION_UNLOAD_CONTAINER );
            MP_REGISTER_ACTION( ACTION_DROP );
            MP_REGISTER_ACTION( ACTION_USE );
            MP_REGISTER_ACTION( ACTION_WEAR );
            MP_REGISTER_ACTION( ACTION_TAKE_OFF );
            MP_REGISTER_ACTION( ACTION_EAT );
            MP_REGISTER_ACTION( ACTION_OPEN_CONSUME );
            MP_REGISTER_ACTION( ACTION_READ );
            MP_REGISTER_ACTION( ACTION_WIELD );
            MP_REGISTER_ACTION( ACTION_UNLOAD );
        } else if( category == _( "Combat" ) ) {
            MP_REGISTER_ACTION( ACTION_CYCLE_MOVE );
            MP_REGISTER_ACTION( ACTION_RESET_MOVE );
            MP_REGISTER_ACTION( ACTION_TOGGLE_RUN );
            MP_REGISTER_ACTION( ACTION_TOGGLE_CROUCH );
            MP_REGISTER_ACTION( ACTION_TOGGLE_PRONE );
            // DDA MP v4.0a-181/209: the movement-mode picker now sends the
            // chosen mode to the host; spells still need a targeting protocol.
            MP_REGISTER_ACTION( ACTION_OPEN_MOVEMENT );
            MP_REGISTER_ACTION( ACTION_FIRE );
            MP_REGISTER_ACTION( ACTION_RELOAD_ITEM );
            MP_REGISTER_ACTION( ACTION_RELOAD_WEAPON );
            MP_REGISTER_ACTION( ACTION_RELOAD_WIELDED );
            // DDA MP v4.0a-210: spellbook + netplay targeting cursor.
            MP_REGISTER_ACTION( ACTION_CAST_SPELL );
            MP_REGISTER_ACTION( ACTION_RECAST_SPELL );
            // DDA MP v4.0a-212: `a`-as-wielded, mend and autoattack.
            MP_REGISTER_ACTION( ACTION_USE_WIELDED );
            MP_REGISTER_ACTION( ACTION_MEND );
            MP_REGISTER_ACTION( ACTION_AUTOATTACK );
            MP_REGISTER_ACTION( ACTION_SELECT_FIRE_MODE );
            // DDA MP v4.0a-187: style and default-ammo pickers run on the
            // mirror and send the choice to the host.
            MP_REGISTER_ACTION( ACTION_SELECT_DEFAULT_AMMO );
            MP_REGISTER_ACTION( ACTION_PICK_STYLE );
            MP_REGISTER_ACTION( ACTION_THROW );
            MP_REGISTER_ACTION( ACTION_THROW_WIELDED );
            MP_REGISTER_ACTION( ACTION_FIRE_BURST );
            // DDA MP v4.0a-210: these are host-global settings; the host
            // applies them and announces the new value.
            MP_REGISTER_ACTION( ACTION_TOGGLE_AUTO_TRAVEL_MODE );
            MP_REGISTER_ACTION( ACTION_TOGGLE_SAFEMODE );
            MP_REGISTER_ACTION( ACTION_TOGGLE_AUTOSAFE );
            MP_REGISTER_ACTION( ACTION_IGNORE_ENEMY );
            MP_REGISTER_ACTION( ACTION_TOGGLE_AUTO_FEATURES );
            MP_REGISTER_ACTION( ACTION_TOGGLE_AUTO_PULP_BUTCHER );
            MP_REGISTER_ACTION( ACTION_TOGGLE_AUTO_MINING );
            MP_REGISTER_ACTION( ACTION_TOGGLE_AUTO_FORAGING );
        } else if( category == _( "Craft" ) ) {
            MP_REGISTER_ACTION( ACTION_CRAFT );
            MP_REGISTER_ACTION( ACTION_RECRAFT );
            MP_REGISTER_ACTION( ACTION_LONGCRAFT );
            MP_REGISTER_ACTION( ACTION_CONSTRUCT );
            MP_REGISTER_ACTION( ACTION_DISASSEMBLE );
        } else if( category == _( "Info" ) ) {
            MP_REGISTER_ACTION( ACTION_PL_INFO );
            // DDA MP v4.0a-182/183/186: morale, the bodypart graph, the medical
            // window and the faction list are read-only on the mirror. Missions
            // and the diary still read or write host-side data that is not
            // mirrored in full; hide them.
            MP_REGISTER_ACTION( ACTION_MORALE );
            MP_REGISTER_ACTION( ACTION_BODYSTATUS );
            MP_REGISTER_ACTION( ACTION_MEDICAL );
            MP_REGISTER_ACTION( ACTION_FACTIONS );
            // DDA MP v4.0a-191: the mission journal is streamed from the host.
            MP_REGISTER_ACTION( ACTION_MISSIONS );
            MP_REGISTER_ACTION( ACTION_MESSAGES );
            // DDA MP v4.0a-210: session-local diary on the mirror.
            MP_REGISTER_ACTION( ACTION_DIARY );
        } else if( category == _( "Misc" ) ) {
            MP_REGISTER_ACTION( ACTION_WAIT );
            MP_REGISTER_ACTION( ACTION_SLEEP );
            // DDA MP v4.0a-210: character lifecycle action, confirmed twice.
            MP_REGISTER_ACTION( ACTION_SUICIDE );
            // DDA MP v4.0a-196/199: bionics and mutations are read-only lists on
            // the mirror; workout picks intensity/duration on the client and
            // runs the engine actor on the host.
            MP_REGISTER_ACTION( ACTION_BIONICS );
            MP_REGISTER_ACTION( ACTION_MUTATIONS );
            MP_REGISTER_ACTION( ACTION_WORKOUT );
            MP_REGISTER_ACTION( ACTION_CONTROL_VEHICLE );
            // DDA MP v4.0a-381: status and damaged parts open the native
            // veh_interact screen on the mirror (no second host uilist).
            entries.emplace_back( MP_ACTION_VEHICLE_INFO, true, -1,
                                  netplay::fork_text( "Vehicle status" ) );
            // DDA MP v4.0a-201: refuel from carried fuel; a direct host
            // action, no menu.
            entries.emplace_back( MP_ACTION_VEHICLE_REFUEL, true, -1,
                                  netplay::fork_text( "Refuel vehicle" ) );
            entries.emplace_back( MP_ACTION_VEHICLE_PARTS, true, -1,
                                  netplay::fork_text( "Vehicle parts" ) );
            MP_REGISTER_ACTION( ACTION_ITEMACTION );
            // DDA MP v4.0a-200: per-character theft mode cycles on the host.
            MP_REGISTER_ACTION( ACTION_TOGGLE_THIEF_MODE );
            // DDA MP v4.0a-174: assistance for a nearby busy player.
            entries.emplace_back( MP_ACTION_HELP_NEARBY, true, 'H',
                                  netplay::fork_text( "Help the busy player" ) );
#if defined(TILES)
            MP_REGISTER_ACTION( ACTION_ZOOM_OUT );
            MP_REGISTER_ACTION( ACTION_ZOOM_IN );
#endif
        }

        if( category != "back" ) {
            std::string msg = _( "Back" );
            msg += "\xE2\x80\xA6";
            entries.emplace_back( 2 * NUM_ACTIONS, true,
                                  hotkey_for_action( ACTION_ACTIONMENU, 1 ), msg );
        }

        std::string title = _( "Actions" );
        if( category != "back" ) {
            title += ": " + uppercase_first_letter( category );
        }

        uilist smenu;
        smenu.settext( title );
        smenu.entries = entries;
        smenu.query();
        const int selection = smenu.ret;

        // DDA MP v4.0a-175: repaint after a menu closes. The client view loop
        // otherwise leaves the parent list visible under the next submenu.
        ui_manager::redraw();

        // DDA MP v4.0a-174: custom entries are resolved before the category
        // handling below (their ids also live above NUM_ACTIONS).
        if( selection == MP_ACTION_HELP_NEARBY ) {
            return MP_ACTION_HELP_NEARBY;
        }
        if( selection == MP_ACTION_VEHICLE_INFO ) {
            return MP_ACTION_VEHICLE_INFO;
        }
        if( selection == MP_ACTION_VEHICLE_REFUEL ) {
            return MP_ACTION_VEHICLE_REFUEL;
        }
        if( selection == MP_ACTION_VEHICLE_PARTS ) {
            return MP_ACTION_VEHICLE_PARTS;
        }

        if( selection < 0 || selection == NUM_ACTIONS ) {
            return ACTION_NULL;
        } else if( selection == 2 * NUM_ACTIONS ) {
            if( category != "back" ) {
                category = "back";
            } else {
                return ACTION_NULL;
            }
        } else if( selection > NUM_ACTIONS ) {
            category = categories_by_int[selection];
        } else {
            return static_cast<action_id>( selection );
        }
    }
#undef MP_REGISTER_ACTION
#undef MP_REGISTER_CATEGORY
}

/* DDA MP v4.0a-72: the client's in-game main menu. Mirrors the host's
 * handle_main_menu for everything a remote player can do locally; saving,
 * debugging, bug-report export and the host entry are omitted, and
 * "Disconnect" replaces quit. Returns a uilist result: an action_id for the
 * action entries, MP_ENTRY_KEYBINDINGS or MP_ENTRY_DISCONNECT otherwise. */
static constexpr int MP_ENTRY_KEYBINDINGS = 90001;
static constexpr int MP_ENTRY_DISCONNECT = 90002;
static constexpr int MP_ENTRY_LONG_WAIT = 90003;

static int mp_client_main_menu()
{
    const input_context ctxt = get_default_mode_input_context();
    std::vector<uilist_entry> entries;

    const auto REGISTER_ACTION = [&]( action_id name ) {
        entries.emplace_back( name, true,
                              hotkey_for_action( name, /*maximum_modifier_count=*/1 ),
                              ctxt.get_action_name( action_ident( name ) ) );
    };

    REGISTER_ACTION( ACTION_HELP );
    // The hotkey is reserved for the uilist keybindings menu.
    entries.emplace_back( MP_ENTRY_KEYBINDINGS, true, std::nullopt,
                          ctxt.get_action_name( action_ident( ACTION_KEYBINDINGS ) ) );
    REGISTER_ACTION( ACTION_OPTIONS );
    REGISTER_ACTION( ACTION_TOGGLE_PANEL_ADM );
    REGISTER_ACTION( ACTION_AUTOPICKUP );
    REGISTER_ACTION( ACTION_AUTONOTES );
    REGISTER_ACTION( ACTION_SAFEMODE );
    REGISTER_ACTION( ACTION_DISTRACTION_MANAGER );
    REGISTER_ACTION( ACTION_COLOR );
    REGISTER_ACTION( ACTION_WORLD_MODS );
    REGISTER_ACTION( ACTION_ACTIONMENU );

    // DDA MP v4.0a-86: long wait, only for a bound session avatar (a watcher
    // must not make the host player pass turns).
    if( netplay::client_avatar_bind_state() == 2 ) {
        entries.emplace_back( MP_ENTRY_LONG_WAIT, true, 'L',
                              netplay::long_wait_active() ?
                              netplay::fork_text( "Long wait mode: ON (pass turns for other players)" ) :
                              netplay::fork_text( "Long wait mode: OFF (pass turns for other players)" ) );
    }

    entries.emplace_back( MP_ENTRY_DISCONNECT, true, 'Q',
                          netplay::fork_text( "Disconnect from server" ) );

    uilist smenu;
    smenu.settext( _( "MAIN MENU" ) );
    smenu.entries = entries;
    // DDA MP v4.0a-86: hide the pre-session main menu behind the client menu.
    {
        ui_adaptor mp_menu_blocker( ui_adaptor::disable_uis_below{} );
        smenu.query();
    }
    return smenu.ret;
}

/* Runs one local entry of the client main menu. Returns true when the session
 * must disconnect. `inv_text`/`char_json` are the latest host payloads, used by
 * the inventory / @ entries. */
static bool mp_client_run_menu_entry( int sel, const std::string &inv_text,
                                      const std::string &char_json )
{
    if( sel == MP_ENTRY_DISCONNECT ) {
        return true;
    }
    if( sel == MP_ENTRY_LONG_WAIT ) {
        const bool mp_lw = !netplay::long_wait_active();
        netplay::set_long_wait( mp_lw );
        // DDA MP v4.0a-88: the host skips AFK sessions in its turn parity.
        netplay::client_send_afk( mp_lw );
        return false;
    }
    if( sel == MP_ENTRY_KEYBINDINGS ) {
        ui_adaptor mp_menu_blocker( ui_adaptor::disable_uis_below{} );
        input_context kb = get_default_mode_input_context();
        kb.display_menu( false );
        return false;
    }
    if( sel < 0 || sel >= NUM_ACTIONS ) {
        return false;
    }
    // DDA MP v4.0a-86: any submenu opened from the client menu must hide the
    // pre-session main menu (the same rule the inventory and @ menus follow).
    ui_adaptor mp_menu_blocker( ui_adaptor::disable_uis_below{} );
    switch( static_cast<action_id>( sel ) ) {
        case ACTION_HELP: {
            help_window hw;
            hw.show();
            break;
        }
        case ACTION_OPTIONS:
            get_options().show( true );
            break;
        case ACTION_TOGGLE_PANEL_ADM:
            panel_manager::get_manager().show_adm();
            break;
        case ACTION_AUTOPICKUP:
            get_auto_pickup().show();
            break;
        case ACTION_AUTONOTES:
            get_auto_notes_settings().show_gui();
            break;
        case ACTION_SAFEMODE:
            get_safemode().show();
            break;
        case ACTION_DISTRACTION_MANAGER:
            get_distraction_manager().show();
            break;
        case ACTION_COLOR:
            all_colors.show_gui();
            break;
        case ACTION_WORLD_MODS:
            if( world_generator && world_generator->active_world ) {
                world_generator->show_active_world_mods(
                    world_generator->active_world->active_mod_order );
            }
            break;
        case ACTION_ACTIONMENU: {
            mp_client_dispatch_action( mp_client_action_menu(), inv_text, char_json );
            break;
        }
        default:
            // Anything else is not a local menu item.
            break;
    }
    return false;
}

/* DDA MP v4.2: native renderer adapter.
 *
 * Instead of replaying pre-resolved sprite ids through a private backend, the
 * client writes the host's raw cell state into its own map and lets the game's
 * single-player renderer (cata_tiles::draw) draw the frame. Terrain, furniture,
 * traps, items, the avatar, lighting and animations then come from the same
 * code path the host uses. The synthesized map lives at a fixed local origin
 * around the client's avatar, so no world save and no mapgen travel is needed;
 * the streamed frame is the renderer's viewport.
 */
static bool mp_native_render_enabled()
{
    static const bool enabled = []() {
        const char *env = std::getenv( "DDA_MP_NATIVE_RENDER" );
        return env == nullptr || env[0] == '\0' || std::string( env ) != "0";
    }();
    return enabled;
}

#if defined(TILES)
static void mp_native_ensure_bubble( const tripoint_abs_ms &center_abs )
{
    static bool ready = false;
    static tripoint_abs_ms bubble_center;
    // The mirror loads an 11-submap map (132 tiles). The visible 49x32 frame
    // needs ~24 tiles of camera margin, so the camera can stay centred while
    // the avatar is at most ~42 tiles from the anchor; 40 keeps that safe.
    constexpr int mp_mirror_reanchor_distance = 40;
    const bool inside = ready &&
                        std::abs( center_abs.x() - bubble_center.x() ) <=
                        mp_mirror_reanchor_distance &&
                        std::abs( center_abs.y() - bubble_center.y() ) <=
                        mp_mirror_reanchor_distance &&
                        center_abs.z() == bubble_center.z();
    if( inside ) {
        return;
    }
    mp_inv_log( "native: ensure bubble begin" );
    const auto mp_bubble_t0 = std::chrono::steady_clock::now();
    map &here = get_map();
    static const ter_id t_open_air( "t_open_air" );
    // The client keeps no save of its own. Fill the mapbuffer with empty,
    // transparent submaps for a 7x7 overmap-tile block (all z levels) so
    // map::load() never runs mapgen, then load that bubble. The streamed
    // frame overwrites the visible cells; everything else stays open air.
    const tripoint_abs_omt omt0 = project_to<coords::omt>( center_abs );
    for( int ox = -3; ox <= 3; ox++ ) {
        for( int oy = -3; oy <= 3; oy++ ) {
            const tripoint_abs_sm base = project_to<coords::sm>(
                                             tripoint_abs_omt( omt0.x() + ox, omt0.y() + oy, omt0.z() ) );
            for( int sx = 0; sx < 2; sx++ ) {
                for( int sy = 0; sy < 2; sy++ ) {
                    for( int z = -OVERMAP_DEPTH; z <= OVERMAP_HEIGHT; z++ ) {
                        const tripoint_abs_sm addr( base.x() + sx, base.y() + sy, z );
                        if( MAPBUFFER.submap_exists( addr ) ) {
                            continue;
                        }
                        auto sm = std::make_unique<submap>();
                        for( int mx = 0; mx < SEEX; mx++ ) {
                            for( int my = 0; my < SEEY; my++ ) {
                                sm->set_ter( point_sm_ms( mx, my ), t_open_air );
                            }
                        }
                        MAPBUFFER.add_submap( addr, sm );
                    }
                }
            }
        }
    }
    const tripoint_abs_sm csm = project_to<coords::sm>( center_abs );
    const tripoint_abs_sm origin( csm.x() - MAPSIZE / 2, csm.y() - MAPSIZE / 2, csm.z() );
    int missing = 0;
    for( int gx = 0; gx < MAPSIZE; gx++ ) {
        for( int gy = 0; gy < MAPSIZE; gy++ ) {
            const tripoint_abs_sm gas = origin + tripoint_rel_sm( gx, gy, 0 );
            const tripoint_abs_sm base = project_to<coords::sm>(
                                             project_to<coords::omt>( gas ) );
            for( int dx = 0; dx < 2; dx++ ) {
                for( int dy = 0; dy < 2; dy++ ) {
                    for( int z = -OVERMAP_DEPTH; z <= OVERMAP_HEIGHT; z++ ) {
                        const tripoint_abs_sm addr( base.x() + dx, base.y() + dy, z );
                        if( !MAPBUFFER.submap_exists( addr ) ) {
                            // DDA MP v4.0a-243: repair any hole in the exact
                            // 11x11 bubble (all z). A missing submap made the
                            // engine's caches emit thousands of debugmsg lines
                            // per frame, which is what made the whole machine
                            // crawl while the host was saving.
                            auto sm = std::make_unique<submap>();
                            for( int mx = 0; mx < SEEX; mx++ ) {
                                for( int my = 0; my < SEEY; my++ ) {
                                    sm->set_ter( point_sm_ms( mx, my ), t_open_air );
                                }
                            }
                            MAPBUFFER.add_submap( addr, sm );
                            ++missing;
                        }
                    }
                }
            }
        }
    }
    const auto mp_fill_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - mp_bubble_t0 ).count();
    mp_inv_log( string_format( "native: submaps ready, missing=%d, overmap (fill=%lldms)",
                               missing, static_cast<long long>( mp_fill_ms ) ) );
    // map::loadn() asks the current overmap for weather settings; the client
    // never loaded one. Create/load the host's overmap chunk first (same world
    // seed, so the base world matches the host's).
    const auto mp_om_t0 = std::chrono::steady_clock::now();
    overmap_buffer.get( project_to<coords::om>( center_abs ).xy() );
    const auto mp_om_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - mp_om_t0 ).count();
    // Populate the grid directly: map::load() also actualizes every submap
    // (map extras/monsters) and reconciles items, which assumes a real save.
    // Only the storage and caches are needed for rendering.
    const auto mp_load_t0 = std::chrono::steady_clock::now();
    here.mp_load_bubble_storage( origin );
    const auto mp_load_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - mp_load_t0 ).count();
    mp_inv_log( string_format( "native: overmap=%lldms load=%lldms",
                               static_cast<long long>( mp_om_ms ),
                               static_cast<long long>( mp_load_ms ) ) );

    mp_inv_log( "native: bubble loaded, placing avatar" );
    if( ready ) {
        mp_inv_log( string_format( "native: re-anchor %d,%d -> %d,%d",
                                   bubble_center.x(), bubble_center.y(),
                                   center_abs.x(), center_abs.y() ) );
    }
    get_avatar().setpos( center_abs, false );
    // The streamed terrain writes go through map::ter_set(), which calls
    // avatar::sees() and therefore indexes the visibility cache. A session
    // without a local world has never built one, so create it here (from the
    // empty bubble) before the first snapshot is applied.
    const auto mp_cache_t0 = std::chrono::steady_clock::now();
    here.build_map_cache_for( center_abs.z(), /*skip_lightmap=*/false, get_avatar() );
    here.update_visibility_cache( center_abs.z() );
    const auto mp_cache_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - mp_cache_t0 ).count();
    ready = true;
    bubble_center = center_abs;
    mp_inv_log( string_format( "native: bubble at %d,%d z%d (cache=%lldms total=%lldms)",
                               center_abs.x(), center_abs.y(), center_abs.z(),
                               static_cast<long long>( mp_cache_ms ),
                               static_cast<long long>(
                                   std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - mp_bubble_t0 ).count() ) ) );
}

static void mp_native_apply_avatar_json()
{
    std::string json;
    if( !netplay::client_character_json( json ) || json.empty() ) {
        return;
    }
    // DDA MP v4.0a-345: the host session NPC now carries the avatar's
    // scenario id, so the mirror no longer needs the old evacuee placeholder.
    static std::string applied;
    if( json == applied ) {
        return;
    }
    static const bool mp_look_on = []() {
        const char *v = std::getenv( "DDA_MP_NATIVE_LOOK" );
        return !( v != nullptr && v[0] != '\0' && std::string( v ) == "0" );
    }();
    if( !mp_look_on ) {
        return;
    }
    // DDA MP v4.0a-117: the panels (and several local UIs) evaluate math
    // conditions against the global avatar, not the passed Character. A stub
    // g->u with no body parts made 'u_val(bmi_permil)' and friends crash the
    // client. Mirror the whole character into g->u and keep only the facts
    // that belong to the client's own view (position, view offset).
    static const bool mp_full_on = []() {
        const char *v = std::getenv( "DDA_MP_FULL_AVATAR" );
        return v == nullptr || v[0] == '\0' || std::string( v ) != "0";
    }();
    if( mp_full_on ) {
        avatar &you = get_avatar();
        const tripoint_abs_ms keep_pos = you.pos_abs();
        const tripoint_rel_ms keep_off = you.view_offset;
        // Older session payloads do not carry identity fields. Keep the
        // client's own created character identity in that case.
        const profession *keep_prof = you.prof;
        const std::set<const profession *> keep_hobbies = you.hobbies;
        const scenario *keep_scenario = get_scenario();
        const bool has_prof = json.find( "\"profession\"" ) != std::string::npos;
        const bool has_hobbies = json.find( "\"hobbies\"" ) != std::string::npos;
        const bool has_scenario = json.find( "\"scenario\"" ) != std::string::npos;
        try {
            JsonValue jv = json_loader::from_string( json );
            you.deserialize( jv.get_object() );
            if( !has_prof ) {
                you.prof = keep_prof;
            }
            if( !has_hobbies ) {
                you.hobbies = keep_hobbies;
            }
            if( !has_scenario ) {
                set_scenario( keep_scenario );
            }
            you.invalidate_mirror_caches();
            you.setpos( keep_pos, false );
            you.view_offset = keep_off;
            applied = json;
            mp_native_avatar_ready = true;
            mp_inv_log( string_format( "native: avatar mirror applied armed=%d weapon=%s worn=%d top=%d",
                                       you.is_armed() ? 1 : 0,
                                       you.get_wielded_item() ?
                                       you.get_wielded_item()->tname().c_str() : "-",
                                       static_cast<int>( you.worn.size() ),
                                       static_cast<int>( you.inv_dump().size() ) ) );
            return;
        } catch( const std::exception &e ) {
            mp_inv_log( std::string( "native: avatar mirror error " ) + e.what() );
        } catch( ... ) {
            mp_inv_log( "native: avatar mirror error unknown" );
        }
    }
    npc *mirror = mp_mirror();
    if( mirror == nullptr ) {
        return;
    }
    // Copy only what the renderer reads for appearance. Deserializing the whole
    // character into g->u also moves it and replaces its sight/effects, which
    // breaks the streamed view; position/vision stay with the client avatar.
    avatar &you = get_avatar();
    you.male = mirror->male;
    static const bool mp_worn_on = []() {
        const char *v = std::getenv( "DDA_MP_NATIVE_WORN" );
        return !( v != nullptr && v[0] != '\0' && std::string( v ) == "0" );
    }();
    if( mp_worn_on ) {
        you.worn = mirror->worn;
        if( item_location w = mirror->get_wielded_item() ) {
            you.set_wielded_item( *w );
        } else {
            you.unwield();
        }
    }
    applied = json;
    mp_inv_log( "native: avatar look applied" );
}
static void mp_native_apply_creatures( const std::vector<snapshot::creature_frame> &creatures )
{
    creature_tracker &tracker = get_creature_tracker();
    // DDA MP v4.0a-244: reuse the already-mirrored monster when its state did
    // not change. Rebuilding every monster on every snapshot reset its
    // animation/facing state, so a standing zombie's sprite alternated
    // between two frames.
    // Monsters have no per-instance numeric id; use their world position and
    // type as the stable key (a standing monster keeps its animation state).
    using mp_mon_key = std::tuple<int, int, int, std::string>;
    static std::map<mp_mon_key, std::pair<std::string, shared_ptr_fast<monster>>> mp_mon_cache;
    static std::map<int, std::pair<std::string, shared_ptr_fast<npc>>> mp_npc_cache;
    std::map<mp_mon_key, std::pair<std::string, shared_ptr_fast<monster>>> next_mons;
    std::map<int, std::pair<std::string, shared_ptr_fast<npc>>> next_npcs;
    for( const snapshot::creature_frame &cf : creatures ) {
        try {
            JsonValue jv = json_loader::from_string( cf.json );
            const tripoint_abs_ms ap( cf.ax, cf.ay, cf.az );
            if( cf.kind == 0 ) {
                auto fresh = std::make_shared<monster>();
                fresh->deserialize( jv.get_object() );
                fresh->facing = static_cast<FacingDirection>( cf.facing );
                fresh->mp_sprite_seed = cf.seed;
                const mp_mon_key key{ cf.ax, cf.ay, cf.az, fresh->type->id.str() };
                auto it = mp_mon_cache.find( key );
                if( it != mp_mon_cache.end() ) {
                    // Keep the same object (and its animation state) and load
                    // the fresh state into it; recreating it every snapshot
                    // made a standing monster's sprite flicker.
                    it->second.second->deserialize( jv.get_object() );
                    it->second.second->setpos( ap, false );
                    it->second.second->facing = static_cast<FacingDirection>( cf.facing );
                    it->second.second->mp_sprite_seed = cf.seed;
                    it->second.first = cf.json;
                    next_mons[key] = it->second;
                } else {
                    fresh->setpos( ap, false );
                    next_mons[key] = { cf.json, fresh };
                }
            } else {
                auto fresh = std::make_shared<npc>();
                fresh->deserialize( jv );
                fresh->facing = static_cast<FacingDirection>( cf.facing );
                const int id = fresh->getID().get_value();
                auto it = mp_npc_cache.find( id );
                if( it != mp_npc_cache.end() ) {
                    it->second.second->deserialize( jv );
                    it->second.second->setpos( ap, false );
                    it->second.second->facing = static_cast<FacingDirection>( cf.facing );
                    it->second.first = cf.json;
                    next_npcs[id] = it->second;
                } else {
                    fresh->setpos( ap, false );
                    next_npcs[id] = { cf.json, fresh };
                }
            }
        } catch( const std::exception &e ) {
            mp_inv_log( std::string( "native: creature " ) + e.what() );
        } catch( ... ) {
            mp_inv_log( "native: creature unknown error" );
        }
    }
    mp_mon_cache = std::move( next_mons );
    mp_npc_cache = std::move( next_npcs );
    tracker.clear();
    tracker.clear_npcs();
    for( auto &entry : mp_mon_cache ) {
        tracker.add( entry.second.second );
    }
    for( auto &entry : mp_npc_cache ) {
        tracker.mp_add_npc( entry.second.second );
    }
}

/* DDA MP v4.0a-244: write the host's minimap visibility into the mirror's
 * visibility cache, so local UI (monster list, compass) sees the same tiles
 * the host's player does, not just the streamed 49x32 frame. */
/* DDA MP v4.0a-245: the client's local `sees` can fail for a distant creature
 * because the mirror has no daylight/lightmap outside the frame. The host only
 * streams creatures its own player sees, so rebuild the compass/creature list
 * from the whole mirror tracker instead of the local LOS test. */
static void mp_native_fill_mon_visible()
{
    avatar &u = get_avatar();
    monster_visible_info &mv = u.get_mon_visible();
    for( auto &t : mv.unique_types ) {
        t.clear();
    }
    for( auto &m : mv.unique_mons ) {
        m.clear();
    }
    std::fill( mv.dangerous.begin(), mv.dangerous.end(), false );
    const tripoint_bub_ms pos = u.pos_bub();
    auto dir_index = []( const direction d ) {
        switch( d ) {
            case direction::ABOVENORTHWEST:
            case direction::NORTHWEST:
            case direction::BELOWNORTHWEST:
                return 7;
            case direction::ABOVENORTH:
            case direction::NORTH:
            case direction::BELOWNORTH:
                return 0;
            case direction::ABOVENORTHEAST:
            case direction::NORTHEAST:
            case direction::BELOWNORTHEAST:
                return 1;
            case direction::ABOVEWEST:
            case direction::WEST:
            case direction::BELOWWEST:
                return 6;
            case direction::ABOVECENTER:
            case direction::CENTER:
            case direction::BELOWCENTER:
                return 8;
            case direction::ABOVEEAST:
            case direction::EAST:
            case direction::BELOWEAST:
                return 2;
            case direction::ABOVESOUTHWEST:
            case direction::SOUTHWEST:
            case direction::BELOWSOUTHWEST:
                return 5;
            case direction::ABOVESOUTH:
            case direction::SOUTH:
            case direction::BELOWSOUTH:
                return 4;
            case direction::ABOVESOUTHEAST:
            case direction::SOUTHEAST:
            case direction::BELOWSOUTHEAST:
                return 3;
            case direction::last:
            default:
                return -1;
        }
    };
    for( monster &mon : g->all_monsters() ) {
        if( mon.is_dead_state() ) {
            continue;
        }
        const int index = dir_index( direction_from( pos.raw().xy(),
                                   mon.pos_bub().raw().xy() ) );
        if( index < 0 ) {
            continue;
        }
        auto &vec = mv.unique_mons[index];
        const auto it = std::find_if( vec.begin(), vec.end(),
        [&]( const std::pair<const mtype *, int> &elem ) {
            return elem.first == mon.type;
        } );
        if( it == vec.end() ) {
            vec.emplace_back( mon.type, 1 );
        } else {
            it->second++;
        }
    }
    for( npc &guy : g->all_npcs() ) {
        const int index = dir_index( direction_from( pos.raw().xy(),
                                   guy.pos_bub().raw().xy() ) );
        if( index >= 0 ) {
            mv.unique_types[index].push_back( &guy );
        }
    }
}

static void mp_native_apply_minimap_visibility()
{
    netplay::minimap_frame mm;
    if( !netplay::client_minimap( mm ) || mm.width <= 0 || mm.height <= 0 ||
        mm.center_x < 0 || mm.center_y < 0 ) {
        return;
    }
    map &here = get_map();
    const tripoint_bub_ms center = get_avatar().pos_bub();
    auto &vc = here.access_cache( center.z() ).visibility_cache;
    for( int dy = 0; dy < mm.height; dy++ ) {
        for( int dx = 0; dx < mm.width; dx++ ) {
            const size_t i = static_cast<size_t>( dy ) * mm.width + dx;
            if( i >= mm.seen.size() || mm.seen[i] == 0 ) {
                continue;
            }
            const tripoint_bub_ms p( center.x() + dx - mm.center_x,
                                     center.y() + dy - mm.center_y, center.z() );
            if( !here.inbounds( p ) ) {
                continue;
            }
            vc[p.x()][p.y()] = mm.seen[i] == 1 ? lit_level::LOW : lit_level::LIT;
        }
    }
}

/* DDA MP v4.0a-298: rebuild a real vehicle object in the mirror map from the
 * host JSON. The streamed vehicle_parts frames remain the renderer fallback
 * for distant/memorized vehicles; this object exists so native veh_interact
 * can inspect parts, cargo and tools with the same engine code as SP. */
static tripoint_abs_sm mp_mirror_vehicle_sm;

static void mp_drop_extras_overlapping( const vehicle &primary );

static void mp_clear_mirror_vehicle()
{
    if( mp_mirror_vehicle == nullptr ) {
        return;
    }
    if( submap *sm = MAPBUFFER.lookup_submap( mp_mirror_vehicle_sm ) ) {
        auto &vehs = sm->vehicles;
        vehs.erase( std::remove_if( vehs.begin(), vehs.end(),
        []( const std::unique_ptr<vehicle> &v ) {
            return v.get() == mp_mirror_vehicle;
        } ), vehs.end() );
    }
    mp_mirror_vehicle = nullptr;
    get_map().clear_vehicle_level_caches();
}

static void mp_native_apply_vehicle_json( const snapshot &snap )
{
    if( !snap.has_vehicle_info ) {
        return;  // broadcast frame: never clear the session's vehicle mirror
    }
    static std::string mp_applied_vehicle_json;
    if( snap.vehicle_json.empty() ) {
        mp_applied_vehicle_json.clear();
        mp_clear_mirror_vehicle();
        return;
    }
    const tripoint_abs_ms host_veh( snap.veh_ax, snap.veh_ay, snap.veh_az );
    const tripoint_abs_ms host_viewer =
        ( snap.veh_ox != 0 || snap.veh_oy != 0 || snap.veh_oz != 0 ) ?
        tripoint_abs_ms( snap.veh_ox, snap.veh_oy, snap.veh_oz ) :
        tripoint_abs_ms( snap.origin_x, snap.origin_y, snap.origin_z );
    const tripoint_abs_ms mirror_abs =
        get_avatar().pos_abs() + ( host_veh - host_viewer );
    const tripoint_abs_sm vsm = project_to<coords::sm>( mirror_abs );
    const tripoint_abs_ms sm_abs = project_to<coords::ms>( vsm );
    const point_sm_ms mirror_pos = rebase_sm( ( mirror_abs - sm_abs ).xy() );

    const bool mp_need_json = snap.vehicle_json != mp_applied_vehicle_json;
    if( mp_need_json ) {
        mp_clear_mirror_vehicle();
        try {
            JsonValue jv = json_loader::from_string( snap.vehicle_json );
            // Empty prototype: the serialized vehicle already carries its
            // type and parts. Constructing from a real prototype first would
            // leave stale fake-part indices after deserialize_parts() clears
            // the parts vector.
            std::unique_ptr<vehicle> veh = std::make_unique<vehicle>( vproto_id() );
            veh->deserialize( jv.get_object() );
            veh->sm_pos = vsm;
            veh->pos = mirror_pos;
            submap *sm = MAPBUFFER.lookup_submap( vsm );
            if( sm == nullptr ) {
                // The vehicle can be just outside the bubble's cached submaps
                // after a re-anchor; create an empty one so the object can be
                // attached and cached for veh_at.
                static const ter_id t_open_air( "t_open_air" );
                auto empty = std::make_unique<submap>();
                for( int mx = 0; mx < SEEX; mx++ ) {
                    for( int my = 0; my < SEEY; my++ ) {
                        empty->set_ter( point_sm_ms( mx, my ), t_open_air );
                    }
                }
                MAPBUFFER.add_submap( vsm, empty );
                sm = MAPBUFFER.lookup_submap( vsm );
            }
            if( sm == nullptr ) {
                mp_inv_log( "vehicle: mirror submap create failed" );
                return;
            }
            sm->vehicles.push_back( std::move( veh ) );
            mp_mirror_vehicle = sm->vehicles.back().get();
            mp_mirror_vehicle_sm = vsm;
            mp_applied_vehicle_json = snap.vehicle_json;
            get_map().clear_vehicle_level_caches();
            get_map().add_vehicle_to_cache( mp_mirror_vehicle );
            mp_drop_extras_overlapping( *mp_mirror_vehicle );
            mp_inv_log( string_format(
                            "vehicle: mirror applied parts=%d pos=%d,%d z%d veh_at=%d p0=%d,%d",
                            mp_mirror_vehicle->part_count(),
                            mirror_abs.x(), mirror_abs.y(), mirror_abs.z(),
                            get_map().veh_at( get_avatar().pos_bub() ).has_value() ? 1 : 0,
                            mp_mirror_vehicle->bub_part_pos( get_map(),
                                    mp_mirror_vehicle->part( 0 ) ).x(),
                            mp_mirror_vehicle->bub_part_pos( get_map(),
                                    mp_mirror_vehicle->part( 0 ) ).y() ) );
        } catch( const std::exception &err ) {
            mp_inv_log( std::string( "vehicle: mirror JSON error " ) + err.what() );
        }
    } else if( mp_mirror_vehicle != nullptr ) {
        // Same JSON, but the avatar may have moved: keep the mirror vehicle
        // anchored to its streamed offset and refresh the veh_at cache.
        mp_mirror_vehicle->sm_pos = vsm;
        mp_mirror_vehicle->pos = mirror_pos;
        get_map().clear_vehicle_level_caches();
        get_map().add_vehicle_to_cache( mp_mirror_vehicle );
        mp_drop_extras_overlapping( *mp_mirror_vehicle );
    }
}

/* DDA MP v4.0a-367: the last interest frame streamed into the mirror map.
 * Items, fields, traps and graffiti are live-only: once a cell leaves the
 * frame, the client must forget them. SP map memory stores only terrain,
 * decoration and symbol, never the transient layers. */
struct mp_stream_frame_rect {
    bool valid = false;
    int x = 0;
    int y = 0;
    int z = 0;
    int w = 0;
    int h = 0;
};
static mp_stream_frame_rect mp_stream_frame;

/* DDA MP v4.0a-369: on-demand full item JSON, keyed by the host item uid.
 * Ground items stay compact in the per-frame stream; when the native UI asks
 * for one item, the full tree replaces the mirror copy and survives later
 * snapshots until the item leaves the interest frame. */
static std::map<std::string, std::string> mp_full_item_json;
static std::map<std::string, tripoint_abs_ms> mp_ground_item_pos;
/* One request per uid per few seconds; the look cursor is redrawn every frame. */
static std::map<std::string, std::chrono::steady_clock::time_point> mp_item_json_requests;

/* DDA MP v4.0a-372: mirror checksum state for the desync test/UI. */
static uint64_t mp_last_mirror_hash_host = 0;
static uint64_t mp_last_mirror_hash_client = 0;
static bool mp_last_mirror_hash_ok = false;
static int mp_mirror_hash_logs = 0;
static uint32_t mp_first_snapshot_revision = 0;
static uint32_t mp_last_snapshot_revision = 0;
static int mp_snapshot_revision_gaps = 0;

static void mp_mirror_hash_bytes( uint64_t &h, const void *data, size_t n )
{
    const unsigned char *p = static_cast<const unsigned char *>( data );
    for( size_t i = 0; i < n; ++i ) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
}

static void mp_mirror_hash_str( uint64_t &h, const std::string &s )
{
    mp_mirror_hash_bytes( h, s.data(), s.size() );
    h ^= 0x1f;
    h *= 1099511628211ULL;
}

static void mp_mirror_hash_u64( uint64_t &h, uint64_t v )
{
    for( int i = 0; i < 8; ++i ) {
        h ^= static_cast<unsigned char>( ( v >> ( i * 8 ) ) & 0xFF );
        h *= 1099511628211ULL;
    }
}

static bool mp_mirror_hash_cell_visible( const tile_cell &t )
{
    const int ll = static_cast<int>( t.light );
    return ll != static_cast<int>( lit_level::BLANK ) &&
           ll != static_cast<int>( lit_level::DARK ) &&
           ll != static_cast<int>( lit_level::MEMORIZED );
}

static std::string mp_mirror_hash_item_key( const item &it )
{
    return string_format( "%s|%d|%d|%d|%d|%d|%s",
                          it.typeId().str().c_str(), it.count(), it.damage(),
                          it.charges, to_turns<int>( it.get_rot() ),
                          it.active ? 1 : 0,
                          it.get_var( "mp_ground_uid", std::string() ).c_str() );
}

static std::string mp_mirror_hash_field_key( const field_entry &fe )
{
    return string_format( "%s|%d", fe.get_field_type().id().str().c_str(),
                          fe.get_field_intensity() );
}

static std::string mp_mirror_hash_vpart_key( const snapshot::vehicle_part_frame &vp )
{
    return string_format( "%d|%d|%d|%s|%s|%d|%d|%d",
                          vp.ax, vp.ay, vp.az, vp.id.c_str(), vp.variant.c_str(),
                          static_cast<int>( vp.sub ), static_cast<int>( vp.rot ),
                          vp.memory ? 1 : 0 );
}

static uint64_t mp_compute_mirror_hash( const snapshot &snap,
                                        const tripoint_bub_ms &center )
{
    if( snap.width <= 0 || snap.height <= 0 ||
        snap.tiles.size() != static_cast<size_t>( snap.width ) * snap.height ) {
        return 0;
    }
    map &here = get_map();
    uint64_t h = 1469598103934665603ULL;
    mp_mirror_hash_u64( h, static_cast<uint64_t>( snap.origin_x ) );
    mp_mirror_hash_u64( h, static_cast<uint64_t>( snap.origin_y ) );
    mp_mirror_hash_u64( h, static_cast<uint64_t>( snap.origin_z ) );
    for( int y = 0; y < snap.height; ++y ) {
        for( int x = 0; x < snap.width; ++x ) {
            const int i = y * snap.width + x;
            const tile_cell &t = snap.tiles[static_cast<size_t>( i )];
            if( !mp_mirror_hash_cell_visible( t ) ) {
                continue;
            }
            mp_mirror_hash_u64( h, static_cast<uint64_t>( i ) );
            const tripoint_bub_ms p = center + tripoint_rel_ms( x - snap.width / 2,
                                       y - snap.height / 2, 0 );
            const bool inbounds = here.inbounds( p );
            mp_mirror_hash_str( h, inbounds ? here.ter( p ).id().str() : std::string() );
            std::string furn;
            if( inbounds ) {
                furn = here.furn( p ).id().str();
                if( furn == "f_null" ) {
                    furn.clear();
                }
            }
            mp_mirror_hash_str( h, furn );
            // Traps are cleared/applied by the same snapshot; use the streamed
            // id here so the checksum does not depend on the trap class layout.
            mp_mirror_hash_str( h, t.trap );
            mp_mirror_hash_str( h, t.vpart );
            if( inbounds ) {
                std::vector<std::string> fields;
                for( const auto &fe : here.field_at( p ) ) {
                    if( fe.second.is_field_alive() ) {
                        fields.push_back( mp_mirror_hash_field_key( fe.second ) );
                    }
                }
                std::sort( fields.begin(), fields.end() );
                for( const std::string &key : fields ) {
                    mp_mirror_hash_str( h, key );
                }
                std::vector<std::string> items;
                for( const item &it : here.i_at( p ) ) {
                    items.push_back( mp_mirror_hash_item_key( it ) );
                }
                std::sort( items.begin(), items.end() );
                for( const std::string &key : items ) {
                    mp_mirror_hash_str( h, key );
                }
            }
            mp_mirror_hash_u64( h, 0xFFFFFFFFu );
        }
    }
    for( const snapshot::creature_frame &cf : snap.creatures ) {
        if( cf.kind == 2 ) {
            continue;
        }
        std::string type;
        int hp = -1;
        int id = -1;
        int attitude = -1;
        uint8_t facing = cf.facing;
        const tripoint_bub_ms cp =
            here.get_bub( tripoint_abs_ms( cf.ax, cf.ay, cf.az ) );
        if( here.inbounds( cp ) ) {
            if( cf.kind == 0 ) {
                if( monster *mon = get_creature_tracker().creature_at<monster>( cp ) ) {
                    type = mon->type != nullptr ? mon->type->id.str() : std::string();
                    hp = mon->get_hp();
                    attitude = static_cast<int>( mon->attitude_to( get_avatar() ) );
                    facing = static_cast<uint8_t>( mon->facing );
                }
            } else {
                if( npc *guy = get_creature_tracker().creature_at<npc>( cp ) ) {
                    type = "npc";
                    hp = guy->get_hp();
                    id = static_cast<int>( guy->getID().get_value() );
                    attitude = static_cast<int>( guy->attitude_to( get_avatar() ) );
                    facing = static_cast<uint8_t>( guy->facing );
                }
            }
        }
        if( type.empty() ) {
            type = "<missing>";
        }
        mp_mirror_hash_u64( h, cf.kind );
        mp_mirror_hash_u64( h, static_cast<uint64_t>( cf.ax ) );
        mp_mirror_hash_u64( h, static_cast<uint64_t>( cf.ay ) );
        mp_mirror_hash_u64( h, static_cast<uint64_t>( cf.az ) );
        mp_mirror_hash_str( h, type );
        mp_mirror_hash_u64( h, static_cast<uint64_t>( hp ) );
        mp_mirror_hash_u64( h, static_cast<uint64_t>( attitude ) );
        mp_mirror_hash_u64( h, facing );
    }
    std::vector<std::string> vparts;
    for( const snapshot::vehicle_part_frame &vp : snap.vehicle_parts ) {
        vparts.push_back( mp_mirror_hash_vpart_key( vp ) );
    }
    std::sort( vparts.begin(), vparts.end() );
    for( const std::string &key : vparts ) {
        mp_mirror_hash_str( h, key );
    }
    mp_mirror_hash_str( h, snap.vehicle_json );
    return h;
}

static void mp_native_request_ground_item_json( const tripoint_bub_ms &p )
{
    map &here = get_map();
    if( !here.inbounds( p ) ) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    for( const item &it : here.i_at( p ) ) {
        const std::string uid = it.get_var( "mp_ground_uid", std::string() );
        if( uid.empty() || mp_full_item_json.find( uid ) != mp_full_item_json.end() ) {
            continue;
        }
        const auto req = mp_item_json_requests.find( uid );
        if( req != mp_item_json_requests.end() &&
            now - req->second < std::chrono::seconds( 5 ) ) {
            continue;
        }
        mp_item_json_requests[uid] = now;
        netplay::client_send_intent( "item_json", 0, {}, uid );
        if( netplay::mp_diag_enabled() ) {
            mp_inv_log( "item json request: uid=" + uid );
        }
    }
}

static void mp_native_replace_ground_item( const std::string &uid,
        const std::string &json )
{
    const auto pos_it = mp_ground_item_pos.find( uid );
    if( pos_it == mp_ground_item_pos.end() ) {
        return;  // not in the current frame; the next snapshot will use the cache
    }
    map &here = get_map();
    const tripoint_bub_ms p = here.get_bub( pos_it->second );
    if( !here.inbounds( p ) ) {
        return;
    }
    auto stack = here.i_at( p );
    for( auto it = stack.begin(); it != stack.end(); ++it ) {
        if( it->get_var( "mp_ground_uid", std::string() ) != uid ) {
            continue;
        }
        item fresh( it->typeId(), calendar::turn );
        try {
            JsonValue jv = json_loader::from_string( json );
            fresh.deserialize( jv.get_object() );
        } catch( ... ) {
            return;
        }
        fresh.set_var( "mp_ground_uid", uid );
        stack.erase( it );
        stack.insert( here, fresh );
        return;
    }
}

static void mp_native_apply_item_json()
{
    std::string uid;
    std::string json;
    while( netplay::client_take_item_json( uid, json ) ) {
        if( uid.empty() || json.empty() ) {
            continue;
        }
        mp_full_item_json[uid] = json;
        mp_native_replace_ground_item( uid, json );
        if( netplay::mp_diag_enabled() ) {
            mp_inv_log( string_format( "item json: uid=%s bytes=%d",
                                       uid.c_str(), static_cast<int>( json.size() ) ) );
        }
    }
}

/* DDA MP v4.0a-374: on-demand full vehicle objects for visible vehicles
 * beyond the one under the avatar. They are attached to the mirror map as
 * real vehicles, so native veh_at/look/examine can inspect them. */
static std::map<tripoint_abs_sm, std::vector<vehicle *>> mp_extra_vehicles;
static std::map<vehicle *, int> mp_extra_vehicle_seen;
static int mp_extra_vehicle_gen = 0;
static constexpr int MP_EXTRA_VEHICLE_TTL = 3;
static std::map<tripoint_abs_ms, std::chrono::steady_clock::time_point> mp_vehicle_json_requests;
static uint64_t mp_last_vehicle_hash_host = 0;
static uint64_t mp_last_vehicle_hash_client = 0;
static bool mp_last_vehicle_hash_ok = false;

static uint64_t mp_vehicle_mirror_hash( const vehicle &veh )
{
    uint64_t h = 1469598103934665603ULL;
    mp_mirror_hash_u64( h, static_cast<uint64_t>( veh.part_count() ) );
    for( int i = 0; i < veh.part_count(); ++i ) {
        const vehicle_part &p = veh.part( i );
        mp_mirror_hash_str( h, p.info().id.str() );
        mp_mirror_hash_u64( h, static_cast<uint64_t>( p.mount.x() ) );
        mp_mirror_hash_u64( h, static_cast<uint64_t>( p.mount.y() ) );
        mp_mirror_hash_u64( h, static_cast<uint64_t>( p.damage() ) );
        mp_mirror_hash_u64( h, static_cast<uint64_t>( p.ammo_remaining() ) );
        const std::vector<item> &tools = veh.get_tools( p );
        mp_mirror_hash_u64( h, static_cast<uint64_t>( tools.size() ) );
        for( const item &tool : tools ) {
            mp_mirror_hash_str( h, tool.typeId().str() );
        }
    }
    return h;
}

static bool mp_is_extra_vehicle( const vehicle *v )
{
    for( const auto &kv : mp_extra_vehicles ) {
        for( const vehicle *extra : kv.second ) {
            if( extra == v ) {
                return true;
            }
        }
    }
    return false;
}

static void mp_remove_extra_vehicles( const std::function<bool( vehicle * )> &pred )
{
    bool removed = false;
    for( auto it = mp_extra_vehicles.begin(); it != mp_extra_vehicles.end(); ) {
        std::vector<vehicle *> &vehs = it->second;
        if( submap *sm = MAPBUFFER.lookup_submap( it->first ) ) {
            auto &sm_vehs = sm->vehicles;
            vehs.erase( std::remove_if( vehs.begin(), vehs.end(),
            [&]( vehicle *v ) {
                if( !pred( v ) ) {
                    return false;
                }
                sm_vehs.erase( std::remove_if( sm_vehs.begin(), sm_vehs.end(),
                [v]( const std::unique_ptr<vehicle> &p ) {
                    return p.get() == v;
                } ), sm_vehs.end() );
                mp_extra_vehicle_seen.erase( v );
                removed = true;
                return true;
            } ), vehs.end() );
        } else {
            for( vehicle *v : vehs ) {
                mp_extra_vehicle_seen.erase( v );
            }
            vehs.clear();
            removed = true;
        }
        if( vehs.empty() ) {
            it = mp_extra_vehicles.erase( it );
        } else {
            ++it;
        }
    }
    if( removed ) {
        get_map().clear_vehicle_level_caches();
    }
}

static void mp_clear_extra_vehicles()
{
    mp_remove_extra_vehicles( []( vehicle * ) {
        return true;
    } );
    mp_extra_vehicle_seen.clear();
}

/* DDA MP v4.0a-377: an extra vehicle is a cache for the currently visible
 * world, not a permanent part of the mirror. Each snapshot marks the extras
 * whose footprint still appears in the live vpart stream; extras that vanish
 * from the stream for several frames are detached, so the client cannot keep
 * stale objects (and stale cargo/tools) after a car leaves the interest range
 * or is destroyed on the host. */
static void mp_prune_extra_vehicles()
{
    ++mp_extra_vehicle_gen;
    std::set<tripoint_abs_ms> live_parts;
    for( const mp_cached_vpart &vp : mp_vparts_cache ) {
        live_parts.insert( vp.pos );
    }
    map &here = get_map();
    mp_remove_extra_vehicles( [&]( vehicle *v ) {
        bool seen = false;
        for( int i = 0; i < v->part_count(); ++i ) {
            const tripoint_abs_ms ap =
                here.get_abs( v->bub_part_pos( here, v->part( i ) ) );
            if( live_parts.count( ap ) > 0 ) {
                seen = true;
                break;
            }
        }
        if( seen ) {
            mp_extra_vehicle_seen[v] = mp_extra_vehicle_gen;
            return false;
        }
        const auto prev = mp_extra_vehicle_seen.find( v );
        if( prev == mp_extra_vehicle_seen.end() ) {
            mp_extra_vehicle_seen[v] = mp_extra_vehicle_gen;
            return false;
        }
        return mp_extra_vehicle_gen - prev->second > MP_EXTRA_VEHICLE_TTL;
    } );
}

/* The session vehicle under the avatar is authoritative. If an on-demand
 * extra object overlaps it, drop the extra so veh_interact/look never pick a
 * stale duplicate. */
static void mp_drop_extras_overlapping( const vehicle &primary )
{
    map &here = get_map();
    std::set<tripoint_bub_ms> primary_parts;
    for( int i = 0; i < primary.part_count(); ++i ) {
        primary_parts.insert( primary.bub_part_pos( here, primary.part( i ) ) );
    }
    mp_remove_extra_vehicles( [&]( vehicle *v ) {
        for( int i = 0; i < v->part_count(); ++i ) {
            if( primary_parts.count( v->bub_part_pos( here, v->part( i ) ) ) > 0 ) {
                return true;
            }
        }
        return false;
    } );
}

static void mp_attach_extra_vehicle( const tripoint_abs_ms &host_veh,
                                     const tripoint_abs_ms &host_viewer,
                                     uint64_t host_hash, const std::string &json )
{
    const tripoint_abs_ms mirror_abs =
        get_avatar().pos_abs() + ( host_veh - host_viewer );
    const tripoint_bub_ms target = get_map().get_bub( mirror_abs );
    if( get_map().inbounds( target ) ) {
        if( const optional_vpart_position existing = get_map().veh_at( target ) ) {
            vehicle *old = &existing->vehicle();
            if( !mp_is_extra_vehicle( old ) ) {
                return;  // the authoritative session vehicle is already there
            }
            // A repeated on-demand request must refresh the extra object, not
            // silently keep the first snapshot of it.
            mp_remove_extra_vehicles( [old]( vehicle *v ) {
                return v == old;
            } );
        }
    }
    const tripoint_abs_sm vsm = project_to<coords::sm>( mirror_abs );
    const tripoint_abs_ms sm_abs = project_to<coords::ms>( vsm );
    const point_sm_ms mirror_pos = rebase_sm( ( mirror_abs - sm_abs ).xy() );
    try {
        JsonValue jv = json_loader::from_string( json );
        std::unique_ptr<vehicle> veh = std::make_unique<vehicle>( vproto_id() );
        veh->deserialize( jv.get_object() );
        veh->sm_pos = vsm;
        veh->pos = mirror_pos;
        submap *sm = MAPBUFFER.lookup_submap( vsm );
        if( sm == nullptr ) {
            static const ter_id t_open_air( "t_open_air" );
            auto empty = std::make_unique<submap>();
            for( int mx = 0; mx < SEEX; mx++ ) {
                for( int my = 0; my < SEEY; my++ ) {
                    empty->set_ter( point_sm_ms( mx, my ), t_open_air );
                }
            }
            MAPBUFFER.add_submap( vsm, empty );
            sm = MAPBUFFER.lookup_submap( vsm );
        }
        if( sm == nullptr ) {
            return;
        }
        vehicle *ptr = veh.get();
        sm->vehicles.push_back( std::move( veh ) );
        mp_extra_vehicles[vsm].push_back( ptr );
        mp_extra_vehicle_seen[ptr] = mp_extra_vehicle_gen;
        get_map().clear_vehicle_level_caches();
        get_map().add_vehicle_to_cache( ptr );
        mp_last_vehicle_hash_host = host_hash;
        mp_last_vehicle_hash_client = mp_vehicle_mirror_hash( *ptr );
        mp_last_vehicle_hash_ok = host_hash == 0 ||
                                  host_hash == mp_last_vehicle_hash_client;
        if( mp_mirror_vehicle != nullptr ) {
            mp_drop_extras_overlapping( *mp_mirror_vehicle );
        }
        mp_inv_log( string_format(
                        "vehicle json: parts=%d pos=%d,%d z%d hash=%llx/%llx ok=%d",
                        ptr->part_count(), mirror_abs.x(), mirror_abs.y(),
                        mirror_abs.z(),
                        static_cast<unsigned long long>( mp_last_vehicle_hash_host ),
                        static_cast<unsigned long long>( mp_last_vehicle_hash_client ),
                        mp_last_vehicle_hash_ok ? 1 : 0 ) );
    } catch( const std::exception &err ) {
        mp_inv_log( std::string( "vehicle json error " ) + err.what() );
    } catch( ... ) {
        mp_inv_log( "vehicle json error unknown" );
    }
}

static void mp_native_apply_vehicle_json_responses()
{
    tripoint_abs_ms veh;
    tripoint_abs_ms viewer;
    uint64_t hash = 0;
    std::string json;
    while( netplay::client_take_vehicle_json( veh, viewer, hash, json ) ) {
        mp_attach_extra_vehicle( veh, viewer, hash, json );
    }
}

static void mp_native_request_vehicle_json( const tripoint_bub_ms &p )
{
    map &here = get_map();
    if( !here.inbounds( p ) || here.veh_at( p ) ) {
        return;  // no part, or the full object is already attached
    }
    const tripoint_abs_ms ap = here.get_abs( p );
    bool has_part = false;
    for( const mp_cached_vpart &vp : mp_vparts_cache ) {
        if( vp.pos == ap ) {
            has_part = true;
            break;
        }
    }
    if( !has_part ) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto req = mp_vehicle_json_requests.find( ap );
    if( req != mp_vehicle_json_requests.end() &&
        now - req->second < std::chrono::seconds( 5 ) ) {
        return;
    }
    mp_vehicle_json_requests[ap] = now;
    const tripoint_bub_ms av = get_avatar().pos_bub();
    netplay::client_send_intent( "vehicle_json", 0,
                                 { p.x() - av.x(), p.y() - av.y(), p.z() - av.z() } );
    if( netplay::mp_diag_enabled() ) {
        mp_inv_log( string_format( "vehicle json request: %d,%d", p.x(), p.y() ) );
    }
}

static void mp_native_apply_snapshot( const snapshot &snap )
{
    const tripoint_abs_ms center_abs( snap.origin_x, snap.origin_y, snap.origin_z );
    // DDA MP v4.0a-232: the frame centre may be offset from the avatar while
    // the look/fire camera is scrolled. Keep the mirror avatar at its real
    // world position; only the view moves.
    const bool mp_looking = mp_cursor == mp_cursor_mode::look;
    const int mp_av_z = mp_looking ? get_avatar().posz() : center_abs.z();
    const tripoint_abs_ms avatar_abs( center_abs.x() - snap.view_dx,
                                      center_abs.y() - snap.view_dy, mp_av_z );
    mp_native_ensure_bubble( tripoint_abs_ms( center_abs.x(), center_abs.y(), mp_av_z ) );
    map &here = get_map();
    get_avatar().setpos( avatar_abs, false );
    // DDA MP v4.0a-252: the avatar JSON (Character::store) has no `facing`, so
    // the mirror used to keep its default RIGHT even while walking left.
    get_avatar().facing = static_cast<FacingDirection>( snap.avatar_facing );
    get_avatar().controlling_vehicle = snap.avatar_controlling;
    get_avatar().oxygen = snap.oxygen;
    get_avatar().netplay_oxygen_max = snap.oxygen_max;
    mp_native_apply_vehicle_json( snap );
    if( netplay::mp_diag_enabled() ) {
        static int mp_oxy_log = 0;
        if( mp_oxy_log < 5 ) {
            ++mp_oxy_log;
            mp_inv_log( string_format( "native: oxygen mirror=%d/%d host=%d/%d",
                                       get_avatar().oxygen, get_avatar().get_oxygen_max(),
                                       snap.oxygen, snap.oxygen_max ) );
        }
    }
    // DDA MP v4.0a-268: the stock vehicle widgets used to gate on u.in_vehicle
    // and then look for a vehicle object the mirror does not have. They now
    // read the streamed values whenever they are valid, so the mirror must NOT
    // fake in_vehicle=true: other local UIs assume that flag implies a real
    // vehicle at the avatar's position.
    netplay::client_set_vehicle_sidebar( snap );
    if( netplay::mp_diag_enabled() && snap.has_vehicle_status ) {
        static std::string mp_veh_sb_last;
        const std::string mp_veh_sb_now = string_format(
                                              "veh sidebar az=[%s] cruise=[%s] fuel=[%s] batt=[%s]",
                                              snap.veh_azimuth.c_str(), snap.veh_cruise.c_str(),
                                              snap.veh_fuel.c_str(), snap.veh_battery.c_str() );
        if( mp_veh_sb_now != mp_veh_sb_last ) {
            mp_veh_sb_last = mp_veh_sb_now;
            mp_inv_log( mp_veh_sb_now );
            mp_inv_log( string_format( "veh widget az=[%s] cruise=[%s] fuel=[%s] batt=[%s]",
                                       display::vehicle_azimuth_text( get_avatar() ).c_str(),
                                       display::vehicle_cruise_text_color( get_avatar() ).first.c_str(),
                                       display::vehicle_fuel_percent_text_color( get_avatar() ).first.c_str(),
                                       display::vehicle_battery_percent_text_color( get_avatar() ).first.c_str() ) );
        }
    }
    if( netplay::mp_diag_enabled() ) {
        static int mp_facing_log = 0;
        if( mp_facing_log < 10 ) {
            ++mp_facing_log;
            mp_inv_log( string_format( "native: avatar facing=%d",
                                       static_cast<int>( snap.avatar_facing ) ) );
        }
    }
    if( netplay::mp_diag_enabled() ) {
        static int mp_apply_no = 0;
        static bool mp_have_last = false;
        static int mp_last_x = 0;
        static int mp_last_y = 0;
        if( !mp_have_last || snap.origin_x != mp_last_x || snap.origin_y != mp_last_y ) {
            mp_have_last = true;
            mp_last_x = snap.origin_x;
            mp_last_y = snap.origin_y;
            ++mp_apply_no;
            mp_inv_log( string_format( "snapapply #%d origin=%d,%d view=%d,%d av=%d,%d",
                                       mp_apply_no, snap.origin_x, snap.origin_y,
                                       snap.view_dx, snap.view_dy,
                                       get_avatar().pos_abs().x(),
                                       get_avatar().pos_abs().y() ) );
        }
    }
    const tripoint_bub_ms center = here.get_bub( center_abs );
    if( !here.inbounds( center ) ) {
        return;
    }
    const int mp_frame_x = center_abs.x() - snap.width / 2;
    const int mp_frame_y = center_abs.y() - snap.height / 2;
    // DDA MP v4.0a-367: cells that left the interest frame must not keep
    // their old ground items, fields, traps or graffiti. Terrain/furniture
    // stay in the mirror and in map memory; the transient layers are
    // live-only, exactly like single player.
    if( mp_stream_frame.valid ) {
        for( int oy = 0; oy < mp_stream_frame.h; ++oy ) {
            for( int ox = 0; ox < mp_stream_frame.w; ++ox ) {
                const int ax = mp_stream_frame.x + ox;
                const int ay = mp_stream_frame.y + oy;
                const bool still_in_frame = mp_stream_frame.z == center_abs.z() &&
                                            ax >= mp_frame_x &&
                                            ax < mp_frame_x + snap.width &&
                                            ay >= mp_frame_y &&
                                            ay < mp_frame_y + snap.height;
                if( still_in_frame ) {
                    continue;
                }
                const tripoint_bub_ms p =
                    here.get_bub( tripoint_abs_ms( ax, ay, mp_stream_frame.z ) );
                if( !here.inbounds( p ) ) {
                    continue;
                }
                here.i_clear( p );
                here.field_at( p ).clear();
                if( !here.tr_at( p ).is_null() ) {
                    here.remove_trap( p );
                }
                if( here.has_graffiti_at( p ) ) {
                    here.delete_graffiti( p );
                }
            }
        }
    }
    if( snap.has_time ) {
        calendar::turn = time_point::from_turn( snap.turn );
        if( !snap.weather.empty() ) {
            const weather_type_id w( snap.weather );
            if( w.is_valid() ) {
                get_weather().weather_id = w;
            }
        }
        g->reset_light_level();
    }
    static const furn_id f_null( "f_null" );
    // DDA MP v4.0a-114: allocate this frame's memory region once; per-cell
    // writes below go to the client avatar's own map memory (the native
    // renderer reads it for everything outside the current sight).
    avatar &you = get_avatar();
    you.prepare_map_memory_region(
        here.get_abs( center + tripoint_rel_ms( -snap.width / 2, -snap.height / 2, 0 ) ),
        here.get_abs( center + tripoint_rel_ms( snap.width / 2, snap.height / 2, 0 ) ) );
    // DDA MP v4.0a-239: streamed item lists, keyed by frame cell index.
    std::map<int, const snapshot::item_tile *> mp_items_by_tile;
    for( const snapshot::item_tile &it : snap.item_tiles ) {
        mp_items_by_tile[it.index] = &it;
    }
    // DDA MP v4.0a-366: full field lists, keyed like the item descriptors.
    std::map<int, const snapshot::field_tile *> mp_fields_by_tile;
    for( const snapshot::field_tile &ft : snap.field_tiles ) {
        mp_fields_by_tile[ft.index] = &ft;
    }
    mp_ground_item_pos.clear();
    const std::vector<mp_cached_vpart> mp_vparts_prev = mp_vparts_cache;
    const bool mp_vparts_prev_same_view = mp_vparts_have_origin && snap.has_origin &&
                                          mp_vparts_ox == snap.origin_x &&
                                          mp_vparts_oy == snap.origin_y &&
                                          mp_vparts_oz == snap.origin_z &&
                                          mp_vparts_vdx == snap.view_dx &&
                                          mp_vparts_vdy == snap.view_dy;
    mp_vparts_cache.clear();
    for( int y = 0; y < snap.height; y++ ) {
        for( int x = 0; x < snap.width; x++ ) {
            const tile_cell &t = snap.tiles[static_cast<size_t>( y ) * snap.width + x];
            const tripoint_bub_ms p = center + tripoint_rel_ms( x - snap.width / 2,
                                       y - snap.height / 2, 0 );
            if( !here.inbounds( p ) ) {
                continue;
            }
            // DDA MP v4.0a-251: bit7 marks a vpart that came from map memory.
            // The native renderer draws it dim via get_vpart_memory_at(); it
            // must not be queued as a live override.
            if( !t.vpart.empty() && ( t.flags & 128 ) == 0 ) {
                std::string vp = t.vpart;
                std::string variant;
                const std::size_t sep = vp.find( '#' );
                if( sep != std::string::npos ) {
                    variant = vp.substr( sep + 1 );
                    vp.resize( sep );
                }
                if( vp.rfind( "vp_", 0 ) == 0 ) {
                    vp.erase( 0, 3 );
                }
                mp_cached_vpart vc;
                vc.pos = here.get_abs( p );
                vc.id = std::move( vp );
                vc.variant = std::move( variant );
                vc.sub = t.vpart_sub == static_cast<uint8_t>( open_ ) ? 1 :
                         t.vpart_sub == static_cast<uint8_t>( broken ) ? 2 : 0;
                vc.rot = t.vpart_rot;
                mp_vparts_cache.push_back( std::move( vc ) );
            }            if( !t.ter.empty() && ter_str_id( t.ter ).is_valid() ) {
                here.ter_set( p, ter_id( t.ter ) );
            }
            if( !t.furn.empty() && t.furn.rfind( "vp_", 0 ) != 0 &&
                furn_str_id( t.furn ).is_valid() ) {
                here.furn_set( p, furn_id( t.furn ) );
            } else {
                here.furn_set( p, f_null );
            }
            if( !t.trap.empty() && trap_str_id( t.trap ).is_valid() ) {
                here.trap_set( p, trap_id( t.trap ) );
            } else if( !here.tr_at( p ).is_null() ) {
                // The host streams a trap only while its viewer can see it.
                // Do not keep a live trap on a cell that no longer reports one.
                here.remove_trap( p );
            }
            // DDA MP v4.0a-114/366: mirror every field on the cell, so the
            // native renderer and field_at()/field_count() see fire + smoke,
            // blood + smoke, etc. exactly like the host. Older hosts without
            // the MPFL section still fall back to the displayed field.
            field &fld = here.field_at( p );
            if( fld.field_count() > 0 ) {
                fld.clear();
            }
            const auto mp_fields_it = mp_fields_by_tile.find( y * snap.width + x );
            if( mp_fields_it != mp_fields_by_tile.end() ) {
                for( const snapshot::field_desc &fd : mp_fields_it->second->fields ) {
                    const field_type_str_id ft( fd.type );
                    if( ft.is_valid() ) {
                        fld.add_field( ft.id(), fd.intensity > 0 ? fd.intensity : 1 );
                    }
                }
            } else if( !t.field.empty() ) {
                const field_type_str_id ft( t.field );
                if( ft.is_valid() ) {
                    fld.add_field( ft.id(), t.field_intensity > 0 ? t.field_intensity : 1 );
                }
            }
            // DDA MP v4.0a-135: graffiti.
            if( here.has_graffiti_at( p ) ) {
                here.delete_graffiti( p );
            }
            if( !t.graffiti.empty() ) {
                here.set_graffiti( p, t.graffiti );
            }
            // The viewer's map memory for cells outside its sight.
            const tripoint_abs_ms ap = here.get_abs( p );
            if( !t.mem_ter.empty() ) {
                you.memorize_terrain( ap, t.mem_ter, t.mem_ter_sub, t.mem_ter_rot );
            }
            if( !t.mem_dec.empty() ) {
                you.memorize_decoration( ap, t.mem_dec, t.mem_dec_sub, t.mem_dec_rot );
            }
            if( t.mem_sym != 0 ) {
                you.memorize_symbol( ap, t.mem_sym );
            }
            here.i_clear( p );
            const auto mp_items_it = mp_items_by_tile.find( y * snap.width + x );
            if( mp_items_it != mp_items_by_tile.end() ) {
                // DDA MP v4.0a-239: real item descriptors. The native renderer
                // draws the items, their layering overlays, the pile badge and
                // the revival "!" itself, with the tile's own light.
                for( const snapshot::item_desc &d : mp_items_it->second->items ) {
                    if( d.type.empty() ) {
                        continue;
                    }
                    if( !d.mtype.empty() ) {
                        const mtype_id mt( d.mtype );
                        if( mt.is_valid() ) {
                            item corpse = item::make_corpse( mt, calendar::turn, "" );
                            // DDA MP v4.0a-259: carry the corpse state that
                            // removes the "!" revival badge. The host sets the
                            // PULPED/FIELD_DRESS/... flags during pulping; the
                            // mirror used to rebuild a fresh revivable corpse.
                            if( d.damage > 0 ) {
                                corpse.set_damage( d.damage );
                            }
                            if( d.corpse_flags & 1 ) {
                                corpse.set_flag( flag_PULPED );
                            }
                            if( d.corpse_flags & 2 ) {
                                corpse.set_flag( flag_FIELD_DRESS );
                            }
                            if( d.corpse_flags & 4 ) {
                                corpse.set_flag( flag_FIELD_DRESS_FAILED );
                            }
                            if( d.corpse_flags & 8 ) {
                                corpse.set_flag( flag_QUARTERED );
                            }
                            if( d.corpse_flags & 16 ) {
                                corpse.set_flag( flag_SKINNED );
                            }
                            if( d.filthy ) {
                                corpse.set_flag( flag_FILTHY );
                            }
                            if( d.rot > 0 ) {
                                corpse.set_rot( time_duration::from_turns( d.rot ) );
                            }
                            if( !d.uid.empty() ) {
                                corpse.set_var( "mp_ground_uid", d.uid );
                                mp_ground_item_pos[d.uid] = ap;
                            }
                            if( !d.owner.empty() && faction_id( d.owner ).is_valid() ) {
                                corpse.set_owner( faction_id( d.owner ) );
                            }
                            here.add_item_or_charges( p, corpse, false );
                        }
                        continue;
                    }
                    if( !item::type_is_defined( itype_id( d.type ) ) ) {
                        continue;
                    }
                    item itm( itype_id( d.type ), calendar::turn );
                    bool mp_full_loaded = false;
                    if( !d.uid.empty() ) {
                        const auto mp_full_it = mp_full_item_json.find( d.uid );
                        if( mp_full_it != mp_full_item_json.end() ) {
                            try {
                                JsonValue jv = json_loader::from_string( mp_full_it->second );
                                itm.deserialize( jv.get_object() );
                                mp_full_loaded = true;
                            } catch( ... ) {
                                // Malformed cached JSON: fall back to compact.
                            }
                        }
                    }
                    if( !mp_full_loaded ) {
                        if( d.seed != 0 ) {
                            itm.seed = d.seed;
                        }
                        if( !d.variant.empty() ) {
                            itm.set_itype_variant( d.variant );
                        }
                    }
                    if( d.charges > 0 ) {
                        itm.charges = static_cast<int>(
                                          std::min<uint32_t>( d.charges, INT_MAX ) );
                    } else if( !mp_full_loaded && d.count > 1 &&
                               ( itm.count_by_charges() || itm.is_magazine() ||
                                 itm.is_ammo() || itm.is_tool() ) ) {
                        itm.charges = d.count;
                    }
                    if( d.rot > 0 ) {
                        itm.set_rot( time_duration::from_turns( d.rot ) );
                    }
                    if( d.active ) {
                        itm.active = true;
                    }
                    if( d.damage > 0 ) {
                        itm.set_damage( d.damage );
                    }
                    if( d.filthy ) {
                        itm.set_flag( flag_FILTHY );
                    }
                    if( !d.uid.empty() ) {
                        itm.set_var( "mp_ground_uid", d.uid );
                        mp_ground_item_pos[d.uid] = ap;
                    }
                    if( !d.owner.empty() && faction_id( d.owner ).is_valid() ) {
                        itm.set_owner( faction_id( d.owner ) );
                    }
                    if( !d.ammo.empty() ) {
                        itm.set_var( "mp_ammo", d.ammo );
                    }
                    if( d.ammo_remaining > 0 ) {
                        itm.set_var( "mp_ammo_remaining",
                                     std::to_string( d.ammo_remaining ) );
                    }
                    here.add_item_or_charges( p, itm, false );
                }
            } else if( string_starts_with( t.item, "corpse_" ) ) {
                // Legacy payload without item descriptors.
                const mtype_id mt( t.item.substr( 7 ) );
                if( mt.is_valid() ) {
                    here.add_item_or_charges( p, item::make_corpse( mt, calendar::turn, "" ),
                                              false );
                }
            } else if( !t.item.empty() && item::type_is_defined( itype_id( t.item ) ) ) {
                item itm( itype_id( t.item ), calendar::turn );
                if( !t.item_variant.empty() ) {
                    itm.set_itype_variant( t.item_variant );
                }
                here.add_item_or_charges( p, itm, false );
            }
        }
    }
    // DDA MP v4.0a-251: merge the wide vehicle list (vehicles outside the
    // streamed frame, e.g. at zoom-out or beyond 24 tiles). Live entries feed
    // the tileset override; memorized entries are stored in the client avatar's
    // own map memory, so the native renderer draws them with MEMORIZED light
    // instead of as bright live cars.
    bool mp_wide_mem = false;
    for( const snapshot::vehicle_part_frame &vp : snap.vehicle_parts ) {
        if( vp.memory ) {
            mp_wide_mem = true;
            break;
        }
    }
    if( mp_wide_mem ) {
        // The per-frame memory region only covers the streamed frame; a
        // remembered car can sit up to 60 tiles away, so widen it once.
        you.prepare_map_memory_region(
            center_abs + tripoint_rel_ms( -60, -60, 0 ),
            center_abs + tripoint_rel_ms( 60, 60, 0 ) );
    }
    int mp_mem_vparts = 0;
    for( const snapshot::vehicle_part_frame &vp : snap.vehicle_parts ) {
        if( vp.memory ) {
            you.memorize_decoration( tripoint_abs_ms( vp.ax, vp.ay, vp.az ),
                                     vp.id, vp.sub, vp.rot );
            ++mp_mem_vparts;
            continue;
        }
        std::string id = vp.id;
        if( id.rfind( "vp_", 0 ) == 0 ) {
            id.erase( 0, 3 );
        }
        mp_cached_vpart vc;
        vc.pos = tripoint_abs_ms( vp.ax, vp.ay, vp.az );
        vc.id = std::move( id );
        vc.variant = vp.variant;
        vc.sub = vp.sub;
        vc.rot = vp.rot;
        mp_vparts_cache.push_back( std::move( vc ) );
    }
    // DDA MP v4.0a-252: hold the previous parts for one snapshot when the
    // streamed section suddenly has none (a one-off visibility-cache refresh
    // used to blink a whole car out and back). A second empty snapshot in a
    // row is taken as authoritative.
    if( !mp_vparts_cache.empty() ) {
        mp_vparts_last_nonempty = true;
        mp_vparts_held = false;
        if( snap.has_origin ) {
            mp_vparts_ox = snap.origin_x;
            mp_vparts_oy = snap.origin_y;
            mp_vparts_oz = snap.origin_z;
            mp_vparts_vdx = snap.view_dx;
            mp_vparts_vdy = snap.view_dy;
            mp_vparts_have_origin = true;
        }
    } else if( !mp_vparts_prev.empty() && mp_vparts_prev_same_view &&
               mp_vparts_last_nonempty && !mp_vparts_held ) {
        mp_vparts_cache = mp_vparts_prev;
        mp_vparts_held = true;
        if( netplay::mp_diag_enabled() ) {
            mp_inv_log( string_format( "native: vehicle cache held n=%d origin=%d,%d",
                                       static_cast<int>( mp_vparts_cache.size() ),
                                       snap.origin_x, snap.origin_y ) );
        }
    } else {
        mp_vparts_last_nonempty = false;
        mp_vparts_held = false;
    }
    mp_prune_extra_vehicles();
    if( netplay::mp_diag_enabled() ) {
        static int mp_vlist_log = 0;
        if( mp_vlist_log < 5 ) {
            ++mp_vlist_log;
            mp_inv_log( string_format( "native: vehicle list n=%d mem=%d (cache=%d)",
                                       static_cast<int>( snap.vehicle_parts.size() ),
                                       mp_mem_vparts,
                                       static_cast<int>( mp_vparts_cache.size() ) ) );
        }
    }
    static const bool mp_creatures_on = []() {
        const char *v = std::getenv( "DDA_MP_NATIVE_CREATURES" );
        return !( v != nullptr && v[0] != '\0' && std::string( v ) == "0" );
    }();
    if( mp_creatures_on ) {
        mp_native_apply_creatures( snap.creatures );
    }
    if( netplay::mp_diag_enabled() ) {
        static int mp_cache_log = 0;
        if( mp_cache_log < 3 ) {
            ++mp_cache_log;
            mp_inv_log( string_format( "native: frame cache creatures=%d vparts=%d",
                                       static_cast<int>( snap.creatures.size() ),
                                       static_cast<int>( mp_vparts_cache.size() ) ) );
        }
    }
    here.build_map_cache_for( center.z(), /*skip_lightmap=*/false, get_avatar() );
    here.update_visibility_cache( center.z() );
    // DDA MP v4.0a-244: the host already told us which map tiles its player
    // can see (the 121x121 minimap block). Without this the client's own
    // visibility cache only covered the streamed frame, so the sidebar
    // creature list and compass ignored monsters until they came very close.
    mp_native_apply_minimap_visibility();
    // DDA MP v4.0a-256: make the host's per-cell light byte authoritative for
    // the streamed frame. The client's own LOS can disagree with the host's
    // viewer (especially while looking around). When it called a memorized car
    // cell visible, the native renderer took the live path (no vehicle object
    // in the mirror) and skipped the memory vpart because invisible[0] was
    // false - the car vanished in the look view.
    if( snap.tiles.size() == snap.cells.size() ) {
        auto &mp_vc = here.access_cache( center.z() ).visibility_cache;
        const uint8_t mp_ll_mem = static_cast<uint8_t>( static_cast<int>( lit_level::MEMORIZED ) );
        const uint8_t mp_ll_dark = static_cast<uint8_t>( static_cast<int>( lit_level::DARK ) );
        const uint8_t mp_ll_blank = static_cast<uint8_t>( static_cast<int>( lit_level::BLANK ) );
        for( int y = 0; y < snap.height; y++ ) {
            for( int x = 0; x < snap.width; x++ ) {
                const tile_cell &t = snap.tiles[static_cast<size_t>( y ) * snap.width + x];
                if( t.light != mp_ll_mem && t.light != mp_ll_dark && t.light != mp_ll_blank ) {
                    continue;
                }
                const tripoint_bub_ms p = center + tripoint_rel_ms( x - snap.width / 2,
                                           y - snap.height / 2, 0 );
                if( !here.inbounds( p ) ) {
                    continue;
                }
                mp_vc[p.x()][p.y()] = lit_level::MEMORIZED;
            }
        }
    }
    // DDA MP v4.0a-127: refresh the avatar's visible-creature cache. The
    // creature mirror is rebuilt on every snapshot, so a cache from an older
    // frame holds dangling npc/mtype pointers; the compass and the creature
    // panel read exactly this cache.
    g->mon_info_update();
    mp_native_fill_mon_visible();
    static int mp_light_logs = 0;
    if( mp_light_logs < 3 ) {
        ++mp_light_logs;
        const lit_level ll = here.get_cache_ref( center.z() ).visibility_cache[center.x()][center.y()];
        mp_inv_log( string_format( "native: light z=%d g=%d ll=%d turn=%d ter=%s furn=%s items=%d",
                                   center.z(), static_cast<int>( g->light_level( center.z() ) ),
                                   static_cast<int>( ll ), to_turn<int>( calendar::turn ),
                                   here.ter( center ).id().str().c_str(),
                                   here.furn( center ).id().str().c_str(),
                                   static_cast<int>( here.i_at( center ).size() ) ) );
    }
    // DDA MP v4.0a-373: per-session revision must advance by exactly one.
    if( snap.revision != 0 ) {
        if( mp_first_snapshot_revision == 0 ) {
            mp_first_snapshot_revision = snap.revision;
        }
        // The same snapshot is re-applied on every draw, so an equal revision
        // is not a gap; only a jump or an out-of-order frame is.
        if( mp_last_snapshot_revision != 0 &&
            snap.revision != mp_last_snapshot_revision &&
            snap.revision != mp_last_snapshot_revision + 1 ) {
            ++mp_snapshot_revision_gaps;
            mp_inv_log( string_format( "snap revision gap prev=%u now=%u",
                                       mp_last_snapshot_revision, snap.revision ) );
        }
        if( snap.revision > mp_last_snapshot_revision ) {
            mp_last_snapshot_revision = snap.revision;
        }
    }
    // DDA MP v4.0a-372: verify the applied mirror against the host checksum.
    mp_last_mirror_hash_host = snap.mirror_hash;
    mp_last_mirror_hash_client = mp_compute_mirror_hash( snap, center );
    mp_last_mirror_hash_ok = snap.mirror_hash == 0 ||
                             mp_last_mirror_hash_host == mp_last_mirror_hash_client;
    const auto mp_hash_now = std::chrono::steady_clock::now();
    static auto mp_last_hash_log = mp_hash_now - std::chrono::seconds( 10 );
    const bool mp_hash_log_now = snap.mirror_hash != 0 &&
                                 ( ( !mp_last_mirror_hash_ok &&
                                     mp_hash_now - mp_last_hash_log > std::chrono::seconds( 5 ) ) ||
                                   mp_mirror_hash_logs < 3 );
    if( mp_hash_log_now ) {
        if( !mp_last_mirror_hash_ok ) {
            mp_last_hash_log = mp_hash_now;
        }
        ++mp_mirror_hash_logs;
        mp_inv_log( string_format(
                        "mirror hash host=%llx client=%llx ok=%d",
                        static_cast<unsigned long long>( mp_last_mirror_hash_host ),
                        static_cast<unsigned long long>( mp_last_mirror_hash_client ),
                        mp_last_mirror_hash_ok ? 1 : 0 ) );
    }
    if( snap.mirror_hash != 0 && !mp_last_mirror_hash_ok ) {
        static auto mp_last_resync = mp_hash_now - std::chrono::seconds( 10 );
        if( mp_hash_now - mp_last_resync > std::chrono::seconds( 5 ) ) {
            mp_last_resync = mp_hash_now;
            mp_inv_log( "mirror hash: requesting full resync" );
            netplay::client_request_snapshot();
        }
    }
    // DDA MP v4.0a-369: keep full JSON only for items still in the frame.
    // The mirror drops items on frame movement, so stale contents must not
    // resurrect an item that is no longer visible.
    for( auto it = mp_full_item_json.begin(); it != mp_full_item_json.end(); ) {
        if( mp_ground_item_pos.find( it->first ) == mp_ground_item_pos.end() ) {
            it = mp_full_item_json.erase( it );
        } else {
            ++it;
        }
    }
    mp_stream_frame.valid = true;
    mp_stream_frame.x = mp_frame_x;
    mp_stream_frame.y = mp_frame_y;
    mp_stream_frame.z = center_abs.z();
    mp_stream_frame.w = snap.width;
    mp_stream_frame.h = snap.height;
}
/// Draw the frame with the game's own renderer. False = caller falls back to
/// the replay backend for this frame.
static bool mp_native_draw_map( void *backend, const snapshot &snap, int dest_x, int dest_y,
                                int tw, int th )
{
    if( backend == nullptr || tw <= 0 || th <= 0 || snap.tiles.empty() || !snap.has_origin ) {
        return false;
    }
    try {
        mp_native_apply_snapshot( snap );
        // cata_tiles::draw places the view with the global POSX/POSY ("player
        // offset inside the terrain window"); the headless client has no
        // game::init_ui, so set them for the streamed viewport.
        const int old_posx = POSX;
        const int old_posy = POSY;
        POSX = snap.width / 2;
        POSY = snap.height / 2;
        const map &here = get_map();
        const tripoint_bub_ms center = here.get_bub(
                                           tripoint_abs_ms( snap.origin_x, snap.origin_y, snap.origin_z ) );
        const bool ok = netplay::tiles_backend_draw_native(
                            backend, dest_x, dest_y, center.x(), center.y(), center.z(),
                            snap.width * tw, snap.height * th );
        POSX = old_posx;
        POSY = old_posy;
        if( !ok ) {
            return false;
        }
        static int mp_native_ok = 0;
        if( mp_native_ok < 3 ) {
            ++mp_native_ok;
            mp_inv_log( string_format( "native: draw ok %dx%d at %d,%d", snap.width,
                                       snap.height, dest_x, dest_y ) );
        }
        return true;
    } catch( const std::exception &e ) {
        mp_inv_log( std::string( "native: " ) + e.what() );
    } catch( ... ) {
        mp_inv_log( "native: unknown error" );
    }
    return false;
}
#endif

static catacurses::window mp_native_terrain_win;
static int mp_ntw_w = -1;
static int mp_ntw_h = -1;
static int mp_ntw_x = -1;
static int mp_ntw_y = -1;

/// DDA MP v4.2: hand the map to the game's normal terrain-window path. The
/// window is marked dirty; curses_drawwindow() then calls cata_tiles::draw()
/// with g->ter_view_p during the regular present, exactly like single player
/// (no separate canvas pass, no extra display-buffer scope, one present).
static void mp_native_setup_terrain_window( int snap_w, int snap_h, int dest_x, int dest_y,
        int tw, int th, int font_w, int font_h )
{
    (void)snap_w;
    (void)snap_h;
    (void)dest_x;
    (void)dest_y;
    if( font_w <= 0 || font_h <= 0 || tw <= 0 || th <= 0 ) {
        return;
    }
    // DDA MP v4.0a-241: the terrain window covers the screen area left of the
    // native sidebar at the tileset's CURRENT pixel size, and the avatar sits
    // at its centre. The streamed frame only fills the mirror map behind it,
    // so the frame dimensions must not control the window: doing that made a
    // zoom change resize the window around the frame instead of the avatar and
    // pushed the character off centre.
    int sb_cols = mp_native_sidebar_width();
    if( sb_cols <= 0 || TERMX <= sb_cols + 16 ) {
        sb_cols = 0;
    }
    const int area_cols = std::max( 1, TERMX - sb_cols );
    const int area_rows = std::max( 1, TERMY );
    const int tiles_w = std::max( 1, area_cols * font_w / tw );
    const int tiles_h = std::max( 1, area_rows * font_h / th );
    // The curses window is measured in normal-font cells (that is what the
    // present copies); the tile renderer is told the area in pixels through
    // TERRAIN_WINDOW_TERM_* and puts the avatar POSX/POSY tiles inside it.
    const int cell_x = 0;
    const int cell_y = 0;
    if( !mp_native_terrain_win || area_cols != mp_ntw_w || area_rows != mp_ntw_h ||
        cell_x != mp_ntw_x || cell_y != mp_ntw_y ) {
        mp_native_terrain_win = catacurses::newwin( area_rows, area_cols, point( cell_x, cell_y ) );
        g->w_terrain = mp_native_terrain_win;
        mp_ntw_w = area_cols;
        mp_ntw_h = area_rows;
        mp_ntw_x = cell_x;
        mp_ntw_y = cell_y;
    }
    TERRAIN_WINDOW_WIDTH = tiles_w;
    TERRAIN_WINDOW_HEIGHT = tiles_h;
    TERRAIN_WINDOW_TERM_WIDTH = area_cols;
    TERRAIN_WINDOW_TERM_HEIGHT = area_rows;
    POSX = tiles_w / 2;
    POSY = tiles_h / 2;
    // ter_view_p is owned by the per-frame camera block (look cursor vs the
    // streamed origin); a zoom re-centre must not reset it.
    if( netplay::mp_diag_enabled() ) {
        static int mp_last_setup_w = 0;
        static int mp_last_setup_h = 0;
        static bool mp_setup_have_last = false;
        if( !mp_setup_have_last || tiles_w != mp_last_setup_w ||
            tiles_h != mp_last_setup_h ) {
            mp_setup_have_last = true;
            mp_last_setup_w = tiles_w;
            mp_last_setup_h = tiles_h;
            const map &hm = get_map();
            mp_inv_log( string_format(
                            "render geom tiles=%dx%d area=%dx%d tw=%d th=%d av=%d,%d tv=%d,%d sub=%d,%d",
                            tiles_w, tiles_h, area_cols, area_rows, tw, th,
                            get_avatar().pos_bub().x(), get_avatar().pos_bub().y(),
                            g->ter_view_p.x(), g->ter_view_p.y(),
                            hm.get_abs_sub().x(), hm.get_abs_sub().y() ) );
        }
    }
    werase( mp_native_terrain_win );
    wnoutrefresh( mp_native_terrain_win );
}

/* DDA MP v4.0a-159: queue the tileset's own "cursor" sprite, exactly like the
 * host's game::draw_cursor spends it. The previous hand-drawn ImGui brackets
 * used a different arm/line geometry than the tileset cursor. */
#if defined(TILES)
static void mp_queue_native_cursor( const snapshot &snap )
{
    tripoint_abs_ms ap;
    tripoint_bub_ms lp;
    if( !mp_cursor_target( snap, ap, lp ) ) {
        return;
    }
    g->draw_cursor( lp );
    // The terrain window is otherwise only refreshed when a new snapshot
    // arrives (a few times a second); the moved reticle must reach the next
    // present at view-loop speed.
    wnoutrefresh( g->w_terrain );
}
#else
static void mp_queue_native_cursor( const snapshot & )
{
}
#endif

#if defined(TILES)
/* DDA MP v4.0a-244: queue the streamed vehicle parts for the next tileset
 * draw. draw_vpart() renders them with the tileset's own part sprites. */
static void mp_queue_native_vparts()
{
    if( mp_vparts_cache.empty() ) {
        return;
    }
    map &here = get_map();
    for( const mp_cached_vpart &v : mp_vparts_cache ) {
        const tripoint_bub_ms p = here.get_bub( v.pos );
        if( !here.inbounds( p ) ) {
            continue;
        }
        // draw_vpart computes angle_to_dir4(veh_dir - 270); feed the angle
        // that yields the host's dir4 value for this part. dir4 is
        // 0=N, 1=W, 2=S, 3=E, i.e. 270 + 90*dir4 degrees in the tileray
        // convention (0=east). The old table had 1 and 3 swapped, so cars
        // facing east/west were drawn facing the opposite way.
        const int deg = 270 + v.rot * 90;
        tilecontext->init_draw_vpart_override( p, vpart_id( v.id ), v.sub,
                                              units::from_degrees( deg ), false,
                                              point_rel_ms::zero, v.variant );
    }
}
#else
static void mp_queue_native_vparts()
{
}
#endif

/* DDA MP v4.0a-251: force the terrain window to draw right now. Tileset
 * overlays (the pickup highlight, streamed vpart overrides) are queued for
 * the next cata_tiles::draw, but an idle host sends no new snapshot and a
 * static frame never marks the window dirty: the overlay stayed in the queue
 * and only appeared after pressing x (which requested a fresh frame). */
static void mp_force_terrain_redraw()
{
    if( g->w_terrain ) {
        werase( g->w_terrain );
        wnoutrefresh( g->w_terrain );
    }
}

/* DDA MP v4.0a-331: the same tiles can_examine_at() marks for the host's
 * choose_adjacent_highlight(), drawn on the client mirror. */
static void mp_queue_examine_highlights()
{
    map &here = get_map();
    const tripoint_bub_ms av = get_avatar().pos_bub();
    for( int dy = -1; dy <= 1; ++dy ) {
        for( int dx = -1; dx <= 1; ++dx ) {
            const tripoint_bub_ms p( av.x() + dx, av.y() + dy, av.z() );
            if( !here.inbounds( p ) ) {
                continue;
            }
            if( !here.impassable_field_at( p ) &&
                can_examine_at( here, p, mp_examine_pickup ) ) {
                g->draw_highlight( p );
            }
        }
    }
}

/* DDA MP v4.0a-331: preferred adjacent tile for headless examine tests. */
static std::optional<point> mp_examine_preferred_off( bool with_pickup )
{
    map &here = get_map();
    const tripoint_bub_ms base = get_avatar().pos_bub();
    // Prefer the station tiles the old auto-target used: they are already
    // streamed as vparts, so the client knows their offsets without a local
    // vehicle object.
    std::optional<point> first_vp;
    for( const mp_cached_vpart &v : mp_vparts_cache ) {
        const tripoint_bub_ms p = here.get_bub( v.pos );
        if( !here.inbounds( p ) || p == base ||
            std::abs( p.x() - base.x() ) > 1 || std::abs( p.y() - base.y() ) > 1 ) {
            continue;
        }
        const point c( p.x() - base.x(), p.y() - base.y() );
        if( !first_vp ) {
            first_vp = c;
        }
        const vpart_id vp_id( v.id );
        if( vp_id.is_valid() ) {
            const vpart_info &vpi = vp_id.obj();
            if( vpi.has_flag( "WORKBENCH" ) || vpi.has_flag( "VEH_TOOLS" ) ) {
                return c;
            }
        }
    }
    if( first_vp ) {
        return first_vp;
    }
    static const point offs[] = {
        { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 },
        { 1, -1 }, { 1, 1 }, { -1, 1 }, { -1, -1 }
    };
    for( const point &c : offs ) {
        const tripoint_bub_ms p( base.x() + c.x, base.y() + c.y, base.z() );
        if( here.inbounds( p ) && !here.impassable_field_at( p ) &&
            can_examine_at( here, p, with_pickup ) ) {
            return c;
        }
    }
    return std::nullopt;
}

/* DDA MP v4.0a-331: choose_adjacent_highlight() on the client. The test
 * harness has no keyboard, so in headless runs pick the preferred direction
 * the old auto-target used (a streamed adjacent vehicle part first). */
static void mp_start_examine_prompt( bool with_pickup )
{
    mp_examine_prompt = true;
    mp_examine_pickup = with_pickup;
    mp_examine_text = with_pickup
                      ? _( "Examine terrain, furniture, or items where?" )
                      : _( "Examine terrain or furniture where?" );

    const char *test_auto = std::getenv( "DDA_MP_TEST_AVATAR_AUTO" );
    const bool force_prompt = std::getenv( "DDA_MP_TEST_EXAMINE_PROMPT" ) != nullptr;
    if( !force_prompt && test_auto != nullptr && test_auto[0] != '\0' &&
        std::string( test_auto ) != "0" ) {
        const point off = mp_examine_preferred_off( with_pickup ).value_or( point( 1, 0 ) );
        netplay::client_send_intent( "examine_at", 0, { off.x, off.y },
                                     with_pickup ? "pickup" : "" );
        mp_inv_log( string_format( "examine_at auto %d,%d pickup=%d",
                                   off.x, off.y, with_pickup ? 1 : 0 ) );
        mp_examine_prompt = false;
        mp_force_terrain_redraw();
        return;
    }
    mp_force_terrain_redraw();
}

/* DDA MP v4.0a-115/160: the width of the native sidebar column. Every
 * renderable panel counts, including the widget-less message log and the
 * pixel minimap: both use the layout width and must keep the streamed map
 * from sliding under the sidebar. */
static int mp_native_sidebar_width()
{
    panel_manager &mgr = panel_manager::get_manager();
    int width = 0;
    for( const window_panel &p : mgr.get_current_layout().panels() ) {
        if( !p.render() ) {
            continue;
        }
        width = std::max( width, p.get_width() );
    }
    return width;
}

/* DDA MP v4.0a-241: where the streamed frame lands on screen. Shared by the
 * snapshot branch and the per-frame zoom re-centre, so the two always agree. */
static void mp_native_compute_canvas( int snap_w, int snap_h, int tw, int th,
                                      int font_w, int font_h, int &dest_x, int &dest_y )
{
    const int canvas_w = snap_w * tw;
    const int canvas_h = snap_h * th;
    if( mp_native_render_enabled() ) {
        // DDA MP v4.0a-241: the terrain window is centred on the avatar, not
        // on the streamed frame. The avatar cell (the frame centre) lands in
        // the middle of the map area, so overlays are placed from there.
        const int sb_cells = mp_native_sidebar_width();
        const int area_w = std::max( 0, TERMX * font_w - sb_cells * font_w );
        dest_x = ( area_w - canvas_w ) / 2;
        dest_y = ( TERMY * font_h - canvas_h ) / 2;
        mp_canvas_cx = area_w / 2.0f;
        mp_canvas_cy = TERMY * font_h / 2.0f;
    } else {
        // Replay layout: centre on the ascii window's interior and shift left
        // by half the streamed sidebar width.
        const int win_x = std::max( 0, ( TERMX - ( snap_w + 2 ) ) / 2 );
        const int win_y = std::max( 0, ( TERMY - ( snap_h + 2 ) ) / 2 );
        const int center_px_x = ( win_x + snap_w / 2 + 1 ) * font_w;
        const int center_px_y = ( win_y + snap_h / 2 + 1 ) * font_h;
        dest_x = center_px_x - canvas_w / 2 - static_cast<int>( mp_sb_overlay_w / 2.0f );
        dest_y = center_px_y - canvas_h / 2;
        mp_canvas_cx = static_cast<float>( center_px_x ) - mp_sb_overlay_w / 2.0f;
        mp_canvas_cy = static_cast<float>( center_px_y );
    }
    mp_canvas_tw = static_cast<float>( tw );
    mp_canvas_th = static_cast<float>( th );
}

/* DDA MP v4.0a-365: the native sidebar (panels, message log and pixel
 * minimap) is on by default; DDA_MP_NATIVE_SIDEBAR=0 keeps the old
 * ImGui/streamed-sheet renderer as a fallback. */
static bool mp_native_sidebar_enabled()
{
    static const bool enabled = []() {
        const char *v = std::getenv( "DDA_MP_NATIVE_SIDEBAR" );
        return v == nullptr || v[0] == '\0' || std::string( v ) != "0";
    }();
    return enabled;
}

static void mp_draw_native_sidebar()
{
    if( !mp_native_sidebar_enabled() ) {
        return;
    }
    // Panels evaluate math conditions against the global avatar; draw them
    // only after the character mirror has been applied to g->u, otherwise a
    // stub avatar (no body parts) crashes widgets like the needs block.
    if( !mp_native_avatar_ready ) {
        return;
    }
    // DDA MP v4.0a-365: the whole sidebar is now drawn by the game's own
    // panel loop, including the message log and the pixel minimap. The log
    // reads the client's Messages list (fed by mp_log_add from EVENT_TEXT),
    // and the pixel minimap reads the streamed minimap block inside
    // pixel_minimap::build_batches. Nothing in the sidebar is painted by the
    // client's ImGui layer any more.
    static bool mp_native_panels_logged = false;
    if( !mp_native_panels_logged && netplay::mp_diag_enabled() ) {
        mp_native_panels_logged = true;
        std::string panels;
        for( const window_panel &panel :
             panel_manager::get_manager().get_current_layout().panels() ) {
            panels += string_format( "%s%s(w=%d,h=%d) ", panel.get_id(),
                                     panel.toggle ? "" : "[off]",
                                     panel.get_width(), panel.get_height() );
        }
        mp_inv_log( string_format( "panels native: messages=%d %s",
                                   static_cast<int>( Messages::size() ), panels ) );
    }
    g->draw_panels( true );
}

/* Black column behind the native panels. It is painted before the UI redraw;
 * g->draw_panels() queues the panel windows (including the native message log
 * and pixel minimap) afterwards, so they always cover this background. */
static void mp_draw_native_sidebar_bg()
{
    if( !mp_native_render_enabled() || !mp_native_avatar_ready ) {
        return;
    }
    const int full_w = mp_native_sidebar_width();
    if( full_w <= 0 || full_w > TERMX ) {
        return;
    }
    const bool right = get_option<std::string>( "SIDEBAR_POSITION" ) == "right";
    catacurses::window bg = catacurses::newwin( TERMY, full_w,
                            point( right ? TERMX - full_w : 0, 0 ) );
    werase( bg );
    wnoutrefresh( bg );
}

/* DDA MP v4.0a-238: host messages carry <color_...> tags (they were printed
 * raw on the client) and must wrap inside the sidebar column. Parse the tags
 * into coloured runs and word-wrap them with the ImGui font metrics. */
static void mp_draw_tagged_text( ImDrawList *dl, float x, float &y, float max_w,
                                 float line_h, const std::string &text,
                                 const ImU32 default_col )
{
    std::vector<std::pair<std::string, ImU32>> runs;
    ImU32 cur = default_col;
    size_t pos = 0;
    while( pos < text.size() ) {
        const size_t lt = text.find( '<', pos );
        if( lt == std::string::npos ) {
            runs.emplace_back( text.substr( pos ), cur );
            break;
        }
        if( lt > pos ) {
            runs.emplace_back( text.substr( pos, lt - pos ), cur );
        }
        const size_t gt = text.find( '>', lt );
        if( gt == std::string::npos ) {
            runs.emplace_back( text.substr( lt ), cur );
            break;
        }
        const std::string tag = text.substr( lt + 1, gt - lt - 1 );
        if( tag == "/color" ) {
            cur = default_col;
        } else if( tag.rfind( "color_", 0 ) == 0 ) {
            const nc_color nc = color_from_string( tag.substr( 6 ) );
            if( nc != c_unset ) {
                cur = cataimgui::ImU32_from_color( nc );
            }
        }
        pos = gt + 1;
    }
    float px = x;
    for( const auto &run : runs ) {
        const std::string &s = run.first;
        if( s.empty() ) {
            continue;
        }
        size_t i = 0;
        while( i < s.size() ) {
            size_t j = i;
            while( j < s.size() && s[j] != ' ' ) {
                ++j;
            }
            while( j < s.size() && s[j] == ' ' ) {
                ++j;
            }
            const std::string word = s.substr( i, j - i );
            const float w = ImGui::CalcTextSize( word.c_str() ).x;
            if( px > x && px + w > x + max_w ) {
                y += line_h;
                px = x;
            }
            dl->AddText( ImVec2( px, y ), run.second, word.c_str() );
            px += w;
            i = j;
        }
    }
    y += line_h;
}

/* DDA MP v4.0a-242: the sheet carries effect ids. Name them for the client log
 * instead of the old generic "Condition changed" - e.g. stepping into blood
 * adds "bloody_feet" and the host has no message for it. */
static std::set<std::string> mp_effect_set( const std::string &s )
{
    std::set<std::string> out;
    std::size_t start = 0;
    while( start <= s.size() ) {
        const std::size_t semi = s.find( ';', start );
        const std::string id = s.substr( start, semi == std::string::npos
                                         ? std::string::npos : semi - start );
        if( !id.empty() ) {
            out.insert( id );
        }
        if( semi == std::string::npos ) {
            break;
        }
        start = semi + 1;
    }
    return out;
}

static std::string mp_effect_label( const std::string &id )
{
    for( const effect &e : get_avatar().get_effects() ) {
        if( e.get_id().str() == id ) {
            const std::string name = e.disp_name();
            if( !name.empty() ) {
                return name;
            }
        }
    }
    // No live instance (the mirror may lag one status): build a temporary
    // effect from the type so the client still shows the translated name.
    const efftype_id eid( id );
    if( eid.is_valid() ) {
        const effect tmp( &eid.obj() );
        const std::string name = tmp.disp_name();
        if( !name.empty() ) {
            return name;
        }
    }
    // The id is still far more useful than the old generic line.
    return id;
}

/* DDA MP v4.0a-243: write the host's seen-overmap block into the client's
 * overmap buffer. The stock map screen and any overmap-based sidebar widget
 * then draw the host's roads, buildings, vehicles and notes. */
static void mp_apply_overmap_block( const netplay::overmap_block &ob )
{
    if( ob.width <= 0 || ob.height <= 0 ) {
        return;
    }
    const point_abs_omt tl( ob.origin_x, ob.origin_y );
    const point_abs_omt br( ob.origin_x + ob.width - 1, ob.origin_y + ob.height - 1 );
    point_abs_om om_tl;
    point_abs_om om_br;
    point_om_omt om_local;
    std::tie( om_tl, om_local ) = project_remain<coords::om>( tl );
    std::tie( om_br, om_local ) = project_remain<coords::om>( br );
    for( int ox = om_tl.x(); ox <= om_br.x(); ox++ ) {
        for( int oy = om_tl.y(); oy <= om_br.y(); oy++ ) {
            // Generates a missing overmap once; the streamed block then
            // overwrites every tile the host player has seen.
            overmap_buffer.get( point_abs_om( ox, oy ) );
        }
    }
    for( const netplay::overmap_block::cell &c : ob.cells ) {
        const tripoint_abs_omt p( ob.origin_x + c.index % ob.width,
                                  ob.origin_y + c.index / ob.width, ob.origin_z );
        overmap_buffer.ter_set( p, oter_str_id( ob.ter_table[c.ter] ).id() );
        overmap_buffer.set_seen( p, static_cast<om_vision_level>( c.vision ) );
        if( c.vehicle != 0 ) {
            overmap_with_local_coords loc = overmap_buffer.get_existing_om_global( p );
            if( loc ) {
                bool found = false;
                for( const auto &v : loc.om->vehicles ) {
                    if( v.second.p.xy() == loc.local.xy() ) {
                        found = true;
                        break;
                    }
                }
                if( !found ) {
                    int key = 0;
                    while( loc.om->vehicles.count( key ) != 0 ) {
                        ++key;
                    }
                    loc.om->vehicles[key] = om_vehicle{ loc.local, "vehicle" };
                }
            }
        }
    }
    for( const netplay::overmap_block::note &n : ob.notes ) {
        const tripoint_abs_omt p( ob.origin_x + n.index % ob.width,
                                  ob.origin_y + n.index / ob.width, ob.origin_z );
        overmap_buffer.add_note( p, n.text );
    }
    mp_inv_log( string_format( "overmap: applied %dx%d seen=%d notes=%d",
                               ob.width, ob.height, static_cast<int>( ob.cells.size() ),
                               static_cast<int>( ob.notes.size() ) ) );
}

/* DDA MP v4.0a-247: show a vanilla host prompt on this client and return the
 * answer. The host is blocked in the matching vanilla UI while we do this. */
static void mp_run_prompt( const netplay::prompt_request &pr )
{
    netplay::prompt_answer ans;
    ans.id = pr.id;
    // DDA MP v4.0a-357 test hook: leave the host prompt unanswered so the
    // timeout/cancel path can be exercised without a human.
    if( const char *drop = std::getenv( "DDA_MP_TEST_PROMPT_DROP" );
        drop != nullptr && drop[0] != '\0' ) {
        mp_inv_log( string_format( "prompt: dropped type=%d id=%u",
                                   static_cast<int>( pr.type ), pr.id ) );
        return;
    }
    // DDA MP v4.0a-311 test hook: answer a bridged integer prompt without a
    // human at the client.
    if( pr.type == netplay::prompt_type::query_int ) {
        if( const char *test_int = std::getenv( "DDA_MP_TEST_PROMPT_INT" );
            test_int != nullptr && test_int[0] != '\0' ) {
            ans.canceled = false;
            ans.text = test_int;
            ans.retval = 0;
            netplay::client_send_prompt_answer( ans );
            mp_inv_log( std::string( "prompt: auto int " ) + test_int );
            return;
        }
    }
    if( pr.type == netplay::prompt_type::direction ) {
        // DDA MP v4.0a-332 test hook: answer a bridged direction without a
        // human at the client.
        if( const char *test_dir = std::getenv( "DDA_MP_TEST_PROMPT_DIR" );
            test_dir != nullptr && test_dir[0] != '\0' ) {
            ans.canceled = false;
            ans.retval = 1;
            ans.text = test_dir;
            netplay::client_send_prompt_answer( ans );
            mp_inv_log( std::string( "prompt: auto dir " ) + test_dir );
            return;
        }
        const std::optional<tripoint_rel_ms> dir =
            choose_direction( pr.text, pr.max_length != 0 );
        ans.canceled = !dir;
        ans.retval = dir ? 1 : 0;
        if( dir ) {
            ans.text = string_format( "%d,%d,%d", dir->x(), dir->y(), dir->z() );
        }
    } else if( pr.type == netplay::prompt_type::query_yn ) {
        if( const char *test_yn = std::getenv( "DDA_MP_TEST_PROMPT_YN" );
            test_yn != nullptr && test_yn[0] != '\0' ) {
            ans.canceled = false;
            ans.retval = std::atoi( test_yn ) != 0 ? 1 : 0;
            netplay::client_send_prompt_answer( ans );
            mp_inv_log( string_format( "prompt: auto yn=%d", ans.retval ) );
            return;
        }
        ans.canceled = false;
        ans.retval = query_yn( "%s", pr.text ) ? 1 : 0;
    } else if( pr.type == netplay::prompt_type::string_input ) {
        string_input_popup popup;
        popup.title( pr.text ).text( pr.value ).max_length( pr.max_length ).width( 40 );
        popup.query_string();
        ans.canceled = popup.canceled();
        ans.text = popup.text();
        ans.retval = ans.canceled || ans.text.empty() ? 0 : 1;
    } else if( pr.type == netplay::prompt_type::query_int ) {
        string_input_popup popup;
        popup.title( pr.text ).text( pr.value ).only_digits( true ).width( 40 );
        popup.query_string();
        ans.canceled = popup.canceled();
        ans.text = popup.text();
        ans.retval = 0;
    } else {
        if( const char *test_ui = std::getenv( "DDA_MP_TEST_PROMPT_UILIST" );
            test_ui != nullptr && test_ui[0] != '\0' && !pr.entries.empty() ) {
            const int idx = std::clamp( std::atoi( test_ui ), 0,
                                        static_cast<int>( pr.entries.size() ) - 1 );
            ans.canceled = false;
            ans.retval = pr.entries[idx].retval;
            ans.index = idx;
            netplay::client_send_prompt_answer( ans );
            mp_inv_log( string_format( "prompt: auto uilist idx=%d ret=%d",
                                       idx, ans.retval ) );
            return;
        }
        if( const char *test_ret = std::getenv( "DDA_MP_TEST_PROMPT_UILIST_RET" );
            test_ret != nullptr && test_ret[0] != '\0' ) {
            const int want = std::atoi( test_ret );
            for( int i = 0; i < static_cast<int>( pr.entries.size() ); ++i ) {
                if( pr.entries[i].retval == want && pr.entries[i].enabled ) {
                    ans.canceled = false;
                    ans.retval = want;
                    ans.index = i;
                    netplay::client_send_prompt_answer( ans );
                    mp_inv_log( string_format( "prompt: auto uilist ret=%d idx=%d",
                                               want, i ) );
                    return;
                }
            }
            mp_inv_log( string_format( "prompt: auto uilist ret=%d not found", want ) );
        }
        uilist menu;
        menu.text = pr.text;
        for( const netplay::prompt_entry &e : pr.entries ) {
            menu.addentry( e.retval, e.enabled, e.key > 0 ? e.key : 0, e.txt );
        }
        if( !pr.entries.empty() ) {
            menu.selected = clamp( pr.selected, 0, static_cast<int>( pr.entries.size() ) - 1 );
        }
        menu.query();
        ans.canceled = menu.ret < 0;
        ans.retval = menu.ret;
        ans.index = menu.selected;
    }
    netplay::client_send_prompt_answer( ans );
    mp_inv_log( string_format( "prompt: type=%d ret=%d idx=%d canceled=%d",
                               static_cast<int>( pr.type ), ans.retval, ans.index,
                               ans.canceled ? 1 : 0 ) );
}

/* DDA MP v4.0a-357: the view loop used to be the only place that drained
 * PROMPT_REQ frames. While a native client modal (trade, vehicle menu,
 * mission UI, dialogue) is open, the host could wait for an answer until its
 * 60 s timeout. ui_manager::redraw() calls this non-blocking hook, so a
 * pending client prompt is handled above whatever modal is currently open.
 * The reentrancy guard keeps the nested prompt's own redraws from recursing. */
void client_pump_prompt()
{
    if( !netplay::client_is_connected() ) {
        return;
    }
    static bool in_prompt = false;
    if( in_prompt ) {
        return;
    }
    netplay::prompt_request pr;
    if( !netplay::client_take_prompt( pr ) ) {
        return;
    }
    in_prompt = true;
    mp_run_prompt( pr );
    in_prompt = false;
}

void run_view_loop()
{
    // DDA MP v4.0a-369: a fresh connection must not reuse on-demand item JSON
    // from a previous world/session (uid values can coincide).
    mp_full_item_json.clear();
    mp_ground_item_pos.clear();
    mp_item_json_requests.clear();
    mp_vehicle_json_requests.clear();
    mp_clear_extra_vehicles();
    mp_first_snapshot_revision = 0;
    mp_last_snapshot_revision = 0;
    mp_snapshot_revision_gaps = 0;
#if defined(TILES)    // Diagnostics trace for the tileset replay renderer. Written next to the
    // exe when the game is launched without a changed working dir.
    static auto mp_tlog = []( const std::string & msg ) {
        if( !mp_netplay_diag_on() ) {
            return;
        }
        try {
                std::ofstream f( netplay::mp_diag_dir() + "\\netplay_tiles.log", std::ios::app );
                if( f ) {
                    f << msg << "\n";
                }
        } catch( ... ) { }
    };
    static int trace_frames = 0;
    auto mp_frame_trace = [&]( const char *what ) {
        if( trace_frames < 200 ) {
            ++trace_frames;
            mp_tlog( string_format( "tiles frame #%d %s", trace_frames, what ) );
        }
    };
#endif
    // Stray debugmsgs (spawn errors, JSON glitches...) must never raise a
    // modal over our fullscreen replay: route them to the debug log and
    // restore the prompt behavior when the view loop ends (RAII handles the
    // early exits too).
    struct mp_prompt_guard {
        ~mp_prompt_guard() {
            debug_suppress_prompts( false );
        }
    } mp_prompts;
    debug_suppress_prompts( true );
    // Track whether the user left on purpose (ESC) to skip the reconnect
    // offer — sudden disconnects offer to rejoin instead.
    bool voluntary_quit = false;
    bool mp_dead = false;

    // Guard against garbage frames: no sane session needs more than this.
    constexpr int SNAP_MAX = 400;
    // DDA MP v3.9: the ASCII replay grid is now a debug feature. The client
    // renders the tileset sprites as soon as a snapshot arrives; flip this to
    // true in code (then rebuild) to also paint the legacy ASCII grid/border
    // under the tile canvas.
    constexpr bool mp_ascii_debug = false;

#if defined(TILES)
    // Tileset replay backend (optional; kept across frames, freed on exit).
    void *tiles_backend = nullptr;
    int font_px_w = 0;
    int font_px_h = 0;
    auto tiles_destroy = [&]() {
        if( tiles_backend != nullptr ) {
            netplay::tiles_backend_destroy( tiles_backend );
            tiles_backend = nullptr;
        }
    };
#endif

    // DDA MP v3.9: the host streams snapshots only on its own turn, so an
    // idle host would leave this loop without a single frame until somebody
    // pressed a key (the menu persisted). Ask for the current picture right
    // after the load and re-ask every second until the first one arrives.
    bool mp_have_picture = false;
    uint32_t mp_last_pic_request = 0;
    auto mp_request_picture = [&]() {
        if( mp_have_picture ) {
            return;
        }
        const uint32_t now = GetTicks();
        if( mp_last_pic_request != 0 && now - mp_last_pic_request < 1000 ) {
            return;
        }
        mp_last_pic_request = now;
        netplay::client_request_snapshot();
    };

    int cur_w = -1;
    int cur_h = -1;
    catacurses::window win;
    // DDA MP v4.0a-7: one-line turn-pacing hint drawn over the picture.
    catacurses::window mp_hint_win;
    std::string mp_hint_text;
    // DDA MP v4.0a-8: character sheet panel (C toggles it).
    catacurses::window mp_sheet_win;
    std::string mp_sheet_text;
    bool mp_sheet_open = true; // the status panel is docked by default
    snapshot mp_sidebar;
    sidebar_frame mp_side;
    // DDA MP v4.0a-11: the client keeps its own message log (the host's log is
    // not streamed). Fed by state diffs and client-side events.
    struct mp_log_line {
        std::string text;
        int type = 0;
        int turn = 0;
    };
    static std::vector<mp_log_line> mp_log;
    static mp_sheet_data mp_prev;
    static int mp_cur_turn = 0;
    auto mp_log_add = []( const std::string & s, int type ) {
        // The host formats its event lines in ITS language. Translate the
        // plain ones again with the client's catalog, so a Russian client
        // does not show the host's English log entries. Formatted strings
        // with names/args are not msgids and remain as sent.
        const std::string txt = to_translation( s ).translated();
        if( mp_log.size() >= 200 ) {
            mp_log.erase( mp_log.begin() );
        }
        mp_log.push_back( { txt, type, mp_cur_turn } );
        mp_inv_log( "clientlog: " + txt );
        // DDA MP v4.0a-170: keep the game's own message history in sync, so the
        // client's "messages" screen (the host's M key) shows the same journal
        // instead of an empty list.
        Messages::add_msg( game_message_params( static_cast<game_message_type>( type ) ), txt );
    };
    static minimap_frame mp_mini_map;
    static bool mp_inv_open = false;
    static int mp_inv_scroll = 0;
    static int mp_inv_sel = 0;
    static std::string mp_inv_text;
    static std::string mp_char_json;
    // DDA MP v4.0a-97: 'g' with items on several adjacent tiles asks which one
    // first (the host's own choose_adjacent_highlight does the same).
    static bool mp_pick_tiles_active = false;
    static int mp_pick_gen = 0;
    static std::vector<point> mp_pick_tiles;
    static int mp_pick_sel = 0;
    // DDA MP v4.0a-10: draw the sidebar in the pixel layer (ImGui) so its
    // position matches the host's exactly and does not depend on the curses
    // grid scale.
    // DDA MP v4.0a-18: a permanent disable_uis_below made the client redraw
    // the whole frame every iteration (visible flicker), so the main menu is
    // hidden only while a popup is open (see the native item menu).
    // DDA MP v4.0a-120: the client loop only renders ImGui's draw data inside
    // an overlay pass (see netplay::overlay_begin/end). The sidebar pixel layer
    // is therefore a plain lambda invoked after the native panels, not a
    // ui_adaptor (whose commands were recorded but never painted).
    auto mp_draw_sidebar_overlay = [&]() {
        const ImGuiIO &io = ImGui::GetIO();
        ImDrawList *dl = ImGui::GetForegroundDrawList();
        const float fs = ImGui::GetFontSize();
        const float pad = fs * 0.6f;
        // DDA MP v4.0a-365: with the native sidebar the log and pixel minimap
        // are painted by g->draw_panels() from packet-backed engine state.
        // Keep this pixel layer only as the replay/fallback renderer.
        if( mp_native_render_enabled() && mp_native_sidebar_enabled() &&
            mp_native_avatar_ready ) {
            return;
        }
        // (throw reticle is drawn by the tileset pass, see line_trail/cursor)
        // DDA MP v4.0a-14: inventory panel (read-only, toggled with 'i').
        {
            // Reaching this point means the native sidebar is disabled or the
            // avatar mirror is not ready yet, so draw the streamed fallback.
            // The host no longer sends the optional SIDEBAR cell sheet, so
            // fall back to the layout width and still paint the client log and
            // minimap in the reserved column.
            const int mp_sb_cells = mp_side.width > 0 ? mp_side.width :
                                    mp_native_sidebar_width();
            if( mp_sb_cells <= 0 ) {
                return;
            }
            const float cw = ImGui::CalcTextSize( "M" ).x;
            const float ch = ImGui::GetTextLineHeight();
            // The native panels start exactly at TERMX - width cells; the log
            // must start there too (the old extra -cw put it one cell left of
            // the sidebar).
            const float x0 = std::max( 0.0f,
                                       io.DisplaySize.x - mp_sb_cells * cw );
            // DDA MP v4.0a-115: the panels themselves are painted by the
            // game's own panel renderer into curses windows; only the
            // client-only log and minimap stay in the pixel layer, below the
            // rows the panels occupy.
            int draw_y = 0;
            {
            dl->AddRectFilled( ImVec2( x0 - cw, 0.0f ), io.DisplaySize, IM_COL32( 0, 0, 0, 210 ) );
            // Real used height: the frame is TERMY rows tall, most of them empty.
            int used_rows = 0;
            for( int row = 0; row < mp_side.height; row++ ) {
                for( int col = 0; col < mp_side.width; col++ ) {
                    const std::string &t = mp_side.cells[static_cast<size_t>( row ) *
                                                          mp_side.width + col].text;
                    if( !t.empty() && t != " " ) {
                        used_rows = row + 1;
                        break;
                    }
                }
            }
            for( int row = 0; row < used_rows; row++ ) {
                // Skip blank rows: the host's panels leave empty lines between
                // blocks, the client shows a tight list.
                bool row_empty = true;
                for( int col = 0; col < mp_side.width; col++ ) {
                    const std::string &t = mp_side.cells[static_cast<size_t>( row ) *
                                                          mp_side.width + col].text;
                    if( !t.empty() && t != " " ) {
                        row_empty = false;
                        break;
                    }
                }
                if( row_empty ) {
                    continue;
                }
                const float y = draw_y * ch;
                if( y + ch > io.DisplaySize.y ) {
                    break;
                }
                int col = 0;
                while( col < mp_side.width ) {
                    const sidebar_cell &c0 = mp_side.cells[static_cast<size_t>( row ) *
                                                           mp_side.width + col];
                    if( c0.text.empty() || c0.text == " " ) {
                        ++col;
                        continue;
                    }
                    std::string run = c0.text;
                    int c = col + 1;
                    while( c < mp_side.width ) {
                        const sidebar_cell &cn = mp_side.cells[static_cast<size_t>( row ) *
                                                               mp_side.width + c];
                        if( cn.text.empty() || cn.color != c0.color ) {
                            break;
                        }
                        run += cn.text;
                        ++c;
                    }
                    dl->AddText( ImVec2( x0 + col * cw, y ),
                                 cataimgui::ImU32_from_color( decode_cell_color( c0.color ) ),
                                 run.c_str() );
                    col = c;
                }
                ++draw_y;
            }
            }
            // DDA MP v4.0a-11: the fallback message log, under the streamed
            // panel sheet. The native path above uses g->draw_panels().
            float ly = draw_y * ch;
            // DDA MP v4.0a-13: creatures this character can see (own list).
            // DDA MP v4.0a-77: the host's compass legend is now computed from
            // this character, so the sidebar already carries the list. The old
            // client-side list stays behind DDA_MP_CLIENT_CRITTER_LIST=1 so the
            // two layouts can still be compared.
            static const bool mp_client_critter_list = []() {
                const char *env = std::getenv( "DDA_MP_CLIENT_CRITTER_LIST" );
                return env != nullptr && env[0] != '\0' && std::string( env ) != "0";
            }();
            int mp_shown = 0;
            const float mp_list_w = std::max( 1.0f, io.DisplaySize.x - x0 );
            for( size_t bi = 0; mp_client_critter_list &&
                 bi < mp_mini_map.beacons.size() &&
                 mp_shown < 12; bi += 2 ) {
                if( ly + ch > io.DisplaySize.y ) {
                    break;
                }
                float slot_x = x0;
                for( int slot = 0; slot < 2 && bi + slot < mp_mini_map.beacons.size(); slot++ ) {
                    const minimap_frame::beacon &bb = mp_mini_map.beacons[bi + slot];
                    if( bb.name.empty() ) {
                        continue;
                    }
                    dl->AddText( ImVec2( slot_x, ly ),
                                 cataimgui::ImU32_from_color(
                                     decode_cell_color( static_cast<int>( bb.color ) ) ),
                                 bb.sym.c_str() );
                    const float sym_w = ImGui::CalcTextSize( bb.sym.c_str() ).x;
                    dl->AddText( ImVec2( slot_x + sym_w + cw * 0.5f, ly ),
                                 IM_COL32( 180, 180, 180, 255 ),
                                 bb.name.c_str() );
                    slot_x += sym_w + cw * 0.5f +
                              ImGui::CalcTextSize( bb.name.c_str() ).x + cw * 1.5f;
                    ++mp_shown;
                }
                ly += ch;
            }
            // Minimap is anchored at the bottom; the log fills the space above.
            // DDA MP v4.0a-229: keep the host's size (2 px per tile, 121x121)
            // and use the transmitted player index; the block is clamped to the
            // map, so it is not cut into black wedges.
            const float mp_dot = 2.0f;
            const float mp_mw = mp_mini_map.width * mp_dot;
            const float mp_mh = mp_mini_map.height * mp_dot;
            const float mp_mini_top = mp_mini_map.width > 0 ?
                                      io.DisplaySize.y - mp_mh - 4.0f :
                                      io.DisplaySize.y;
            const int mp_fit = static_cast<int>( ( mp_mini_top - ch - ly ) / ch );
            if( mp_fit > 0 && !mp_log.empty() ) {
                const int mp_shown_lines = mp_fit;
                const int first = std::max( 0, static_cast<int>( mp_log.size() ) - mp_shown_lines );
                for( int i = first; i < static_cast<int>( mp_log.size() ); i++ ) {
                    const mp_log_line &ml = mp_log[static_cast<size_t>( i )];
                    if( ly + ch > mp_mini_top ) {
                        break;
                    }
                    // Same ageing as the host's message log (game turns):
                    // fresh -> slightly old -> dark gray.
                    const int mp_age = mp_cur_turn - ml.turn;
                    nc_color ml_col;
                    if( mp_age <= 5 ) {
                        ml_col = msgtype_to_color( static_cast<game_message_type>( ml.type ), false );
                    } else if( mp_age <= 10 ) {
                        ml_col = msgtype_to_color( static_cast<game_message_type>( ml.type ), true );
                    } else {
                        ml_col = c_dark_gray;
                    }
                    mp_draw_tagged_text( dl, x0, ly, std::max( 40.0f, io.DisplaySize.x - x0 - cw ),
                                         ch, ml.text, cataimgui::ImU32_from_color( ml_col ) );
                }
            }
            // DDA MP v4.0a-12: overmap minimap (host-coloured tiles).
            if( mp_mini_map.width > 0 && mp_mini_map.height > 0 &&
                mp_mini_map.color.size() == static_cast<size_t>( mp_mini_map.width ) *
                mp_mini_map.height ) {
                // Center the block inside the sidebar column (like the host's panel).
                const float mp_panel_w = mp_sb_cells * cw;
                float mx = x0 + std::max( 0.0f, ( mp_panel_w - mp_mw ) / 2.0f );
                mx = std::max( x0, std::min( mx, io.DisplaySize.x - mp_mw ) );
                const int mm_cx = mp_mini_map.center_x >= 0 ?
                                  mp_mini_map.center_x : mp_mini_map.width / 2;
                const int mm_cy = mp_mini_map.center_y >= 0 ?
                                  mp_mini_map.center_y : mp_mini_map.height / 2;
                if( mp_mini_top + mp_mh <= io.DisplaySize.y + 1.0f ) {
                    const float mini_y = mp_mini_top;
                    // Clear the whole sidebar strip from the minimap's top
                    // down: with a very tall panel layout the message log can
                    // otherwise leave a stray line beside the block.
                    dl->AddRectFilled( ImVec2( x0, mini_y ), ImVec2( io.DisplaySize.x,
                                       io.DisplaySize.y ), IM_COL32( 0, 0, 0, 255 ) );
                    dl->AddRectFilled( ImVec2( mx, mini_y ), ImVec2( mx + mp_mw, mini_y + mp_mh ),
                                       IM_COL32( 0, 0, 0, 255 ) );
                    for( int yy = 0; yy < mp_mini_map.height; yy++ ) {
                        for( int xx = 0; xx < mp_mini_map.width; xx++ ) {
                            const size_t mi = static_cast<size_t>( yy ) * mp_mini_map.width + xx;
                            const int light = mi < mp_mini_map.seen.size() ?
                                              static_cast<int>( mp_mini_map.seen[mi] ) : 0;
                            if( light == 0 ) {
                                continue; // DARK/BLANK: not drawn, like the host
                            }
                            const int ci = static_cast<int>( mp_mini_map.color[mi] );
                            const ImU32 base = cataimgui::ImU32_from_color(
                                                   decode_cell_color( ci ) );
                            // LOW light: keep the terrain colour but dim it.
                            const ImU32 col = light == 1 ? ( base & 0x00FFFFFF ) | 0x80000000 :
                                              base;
                            dl->AddRectFilled( ImVec2( mx + xx * mp_dot + 0.5f, mini_y + yy * mp_dot + 0.5f ),
                                               ImVec2( mx + ( xx + 1 ) * mp_dot - 0.5f,
                                                       mini_y + ( yy + 1 ) * mp_dot - 0.5f ), col );
                        }
                    }
                    // Critter beacons (diamonds), like the host's minimap.
                    for( const minimap_frame::beacon &b : mp_mini_map.beacons ) {
                        const int bxx = mm_cx + b.dx;
                        const int byy = mm_cy + b.dy;
                        if( bxx < 0 || bxx >= mp_mini_map.width ||
                            byy < 0 || byy >= mp_mini_map.height ) {
                            continue;
                        }
                        const float bx = mx + bxx * mp_dot + mp_dot / 2.0f;
                        const float by = mini_y + byy * mp_dot + mp_dot / 2.0f;
                        const ImU32 bcol = cataimgui::ImU32_from_color(
                                               decode_cell_color( static_cast<int>( b.color ) ) );
                        dl->AddQuadFilled( ImVec2( bx, by - mp_dot ), ImVec2( bx + mp_dot, by ),
                                           ImVec2( bx, by + mp_dot ), ImVec2( bx - mp_dot, by ), bcol );
                    }
                    // Player marker: white diamond at the transmitted index.
                    const float cx = mx + mm_cx * mp_dot + mp_dot / 2.0f;
                    const float cy = mini_y + mm_cy * mp_dot + mp_dot / 2.0f;
                    dl->AddQuadFilled( ImVec2( cx, cy - mp_dot * 0.6f ), ImVec2( cx + mp_dot * 0.6f, cy ),
                                       ImVec2( cx, cy + mp_dot * 0.6f ), ImVec2( cx - mp_dot * 0.6f, cy ),
                                       IM_COL32( 255, 255, 255, 255 ) );
                }
            }
            mp_sb_overlay_w = io.DisplaySize.x - x0;
            return;
        }
        if( !mp_sheet_open || mp_sheet_text.empty() ) {
            return;
        }
        const mp_sheet_data d = mp_parse_sheet( mp_sheet_text );
        if( !d.valid ) {
            return;
        }
        const std::vector<std::string> lines = mp_sheet_lines( d );
        float maxw = 0.0f;
        for( const std::string &l : lines ) {
            maxw = std::max( maxw, ImGui::CalcTextSize( l.c_str() ).x );
        }
        const float x0 = std::max( 0.0f, io.DisplaySize.x - maxw - pad * 2.0f );
        mp_sb_overlay_w = io.DisplaySize.x - x0;
        dl->AddRectFilled( ImVec2( x0, 0.0f ), io.DisplaySize, IM_COL32( 0, 0, 0, 170 ) );
        float y = pad;
        for( const std::string &l : lines ) {
            if( y + fs > io.DisplaySize.y ) {
                break;
            }
            dl->AddText( ImVec2( x0 + pad, y ), IM_COL32( 220, 220, 220, 255 ), l.c_str() );
            y += ImGui::GetTextLineHeight();
        }
    };

    auto ensure_window = [&]( int width, int height ) {
        if( cur_w == width && cur_h == height ) {
            return;
        }
        cur_w = width;
        cur_h = height;
        win = catacurses::newwin( cur_h + 2, cur_w + 2,
                                  point( std::max( 0, ( TERMX - ( cur_w + 2 ) ) / 2 ),
                                         std::max( 0, ( TERMY - ( cur_h + 2 ) ) / 2 ) ) );
    };

    // DDA MP v4.0a-289: ack stdscr every frame, exactly like main_menu/game do.
    // tiles_backend_clear_screen bumps the curses render epoch; without a
    // background_pane the input pump later repaints an empty stdscr over the
    // tile canvas and presents a black frame between two correct ones.
    background_pane mp_netplay_background;

    while( !voluntary_quit ) {
        input_context ctxt( "NETPLAY_VIEW", keyboard_mode::keycode );
        // DDA MP v4.0a-7: always redraw at ~33 fps. A step's picture arrives
        // between world turns; polling only every 150 ms made it appear "after
        // the tick" depending on when it landed.
        ctxt.set_timeout( 30 );
        ctxt.register_action( "QUIT" );
        ctxt.register_action( "ANY_INPUT" );
        ctxt.register_directions();

        // DDA MP v4.0a-9: report our terminal size so the host renders the
        // sidebar to fit instead of letting the client clip it. Declared per
        // connection so a reconnect always resends it to the new session.
        int mp_last_cols = -1;
        int mp_last_rows = -1;

        while( client_is_connected() && !voluntary_quit ) {
            {
                // DDA MP v4.0a-247: a vanilla host prompt for this session runs
                // here, on the client, and blocks until answered.
                netplay::prompt_request mp_pr;
                if( netplay::client_take_prompt( mp_pr ) ) {
                    mp_run_prompt( mp_pr );
                    continue;
                }
            }
            {
                int mp_cols = TERMX;
                int mp_rows = TERMY;
                // Curses-only builds report 0x0; keep the terminal fallback.
                int dc = 0;
                int dr = 0;
                netplay::drawable_cells( dc, dr );
                if( dc > 0 && dr > 0 ) {
                    mp_cols = dc;
                    mp_rows = dr;
                }
                // DDA MP v4.0a-117: the sidebar is drawn natively beside the
                // map, so the host must render only the map columns. Without
                // this the frame covers the sidebar's column and the panels
                // overlap the right edge of the map.
                if( mp_native_render_enabled() ) {
                    const int sb_cols = mp_native_sidebar_width();
                    if( sb_cols > 0 && mp_cols > sb_cols + 16 ) {
                        mp_cols -= sb_cols;
                    }
                }
                // DDA MP v4.0a-241: the host streams a frame measured in map
                // tiles, but the same terminal shows fewer tiles when zoomed in
                // and more when zoomed out. Ask for the count that actually
                // fits the pixel area, like the host's own terrain window.
                int mp_view_cols = mp_cols;
                int mp_view_rows = mp_rows;
#if defined(TILES)
                if( mp_native_render_enabled() ) {
                    if( font_px_w <= 0 || font_px_h <= 0 ) {
                        netplay::tiles_backend_font_size( font_px_w, font_px_h );
                    }
                    int mp_tw = font_px_w;
                    int mp_th = font_px_h;
                    if( tilecontext != nullptr ) {
                        mp_tw = tilecontext->get_tile_width();
                        mp_th = tilecontext->get_tile_height();
                    }
                    if( mp_tw > 0 && mp_th > 0 && font_px_w > 0 && font_px_h > 0 ) {
                        mp_view_cols = std::max( 1, mp_cols * font_px_w / mp_tw );
                        mp_view_rows = std::max( 1, mp_rows * font_px_h / mp_th );
                    }
                }
#endif
                if( mp_view_cols != mp_last_cols || mp_view_rows != mp_last_rows ) {
                    mp_last_cols = mp_view_cols;
                    mp_last_rows = mp_view_rows;
                    netplay::client_send_view( mp_view_cols, mp_view_rows );
                    // The frame size just changed (zoom or window resize): ask
                    // for a fresh picture so the new geometry has data at once.
                    netplay::client_request_snapshot();
                }
            }
            // DDA MP v4.0a-88: long wait no longer sends WAIT orders; the client
            // only tells the host it is AFK (see the menu toggle), so the active
            // player's actions drive the world turns one by one.
            // DDA MP v4.0a-7: turn-pacing hint from the host ("waiting for
            // other players..."), shown above the picture and in the title.
            {
                std::string mp_hint;
                if( netplay::client_take_hover( mp_hint ) ) {
                    // Translate the host's hover line into the client's
                    // language (e.g. the host's English "Waiting for other
                    // players..."). The host long-wait case is suppressed on
                    // the host side entirely.
                    const std::string mp_hint_local = to_translation( mp_hint ).translated();
                    mp_hint_text = mp_hint_local;
                    netplay::client_status_hint( mp_hint_local );
                }
                std::string mp_sheet;
                if( netplay::client_sheet( mp_sheet ) ) {
                    mp_sheet_text = std::move( mp_sheet );
                    const mp_sheet_data d = mp_parse_sheet( mp_sheet_text );
                    if( d.valid ) {
                        if( d.turn > 0 ) {
                            mp_cur_turn = d.turn;
                        }
                        if( mp_prev.valid ) {
                            if( d.hp < mp_prev.hp ) {
                                mp_log_add( string_format( netplay::fork_text( "Lost %d HP" ),
                                                           mp_prev.hp - d.hp ),
                                            static_cast<int>( m_bad ) );
                            } else if( d.hp > mp_prev.hp ) {
                                mp_log_add( string_format( netplay::fork_text( "Regained %d HP" ),
                                                           d.hp - mp_prev.hp ),
                                            static_cast<int>( m_good ) );
                            }
                            if( d.hunger >= mp_prev.hunger + 10 ) {
                                mp_log_add( string_format( netplay::fork_text( "Hunger: %d" ), d.hunger ),
                                            static_cast<int>( m_warning ) );
                            }
                            if( d.thirst >= mp_prev.thirst + 10 ) {
                                mp_log_add( string_format( netplay::fork_text( "Thirst: %d" ), d.thirst ),
                                            static_cast<int>( m_info ) );
                            }
                            if( d.pain > mp_prev.pain ) {
                                mp_log_add( string_format( netplay::fork_text( "Pain: %d" ), d.pain ),
                                            static_cast<int>( m_bad ) );
                            }
                            if( d.effects != mp_prev.effects ) {
                                // DDA MP v4.0a-242: show which effect appeared
                                // or ended instead of a vague line.
                                const std::set<std::string> before =
                                    mp_effect_set( mp_prev.effects );
                                const std::set<std::string> after =
                                    mp_effect_set( d.effects );
                                for( const std::string &id : after ) {
                                    if( before.find( id ) == before.end() ) {
                                        mp_log_add( "+ " + mp_effect_label( id ),
                                                    static_cast<int>( m_info ) );
                                    }
                                }
                                for( const std::string &id : before ) {
                                    if( after.find( id ) == after.end() ) {
                                        mp_log_add( "- " + mp_effect_label( id ),
                                                    static_cast<int>( m_info ) );
                                    }
                                }
                            }
                        }
                        mp_prev = d;
                    }
                }
                // Host-rendered panels are no longer streamed: the client
                // draws the same panels itself from its character mirror.
                netplay::client_minimap( mp_mini_map );
                {
                    // DDA MP v4.0a-243: apply a fresh seen-overmap block so the
                    // stock map screen and overmap-based sidebar widgets match
                    // the host.
                    netplay::overmap_block mp_om_block;
                    if( netplay::client_take_overmap( mp_om_block ) ) {
                        mp_apply_overmap_block( mp_om_block );
                    }
                }
                if( netplay::mp_diag_enabled() ) {
                    // Forensics: did the minimap data actually change?
                    static std::size_t mp_mini_hash = 0;
                    std::size_t h = 0;
                    for( uint8_t c : mp_mini_map.color ) {
                        h = h * 131u + c;
                    }
                    for( uint8_t c : mp_mini_map.seen ) {
                        h = h * 131u + c;
                    }
                    if( h != mp_mini_hash ) {
                        mp_mini_hash = h;
                        mp_inv_log( string_format( "minimap update h=%zu w=%d h=%d",
                                                   h, mp_mini_map.width, mp_mini_map.height ) );
                    }
                }
                mp_aim_minimap = mp_mini_map;
                netplay::client_aim_targets( mp_aim_targets );
                {
                    std::string mp_inv;
                    if( netplay::client_inventory( mp_inv ) ) {
                        mp_inv_text = std::move( mp_inv );
                    }
                }
                // DDA MP v4.0a-90: a pickup listing from the host opens the
                // client's own selector right away.
                {
                    std::string mp_pick;
                    if( netplay::client_pickup_packet( mp_pick ) ) {
                        mp_pick_tiles_active = false;
                        mp_run_pickup( mp_pick );
                    }
                }
                // DDA MP v4.0a-97: several adjacent tiles have items - ask
                // which one to pick from before listing them.
                {
                    std::string mp_tiles;
                    if( netplay::client_pickup_tiles( mp_tiles ) ) {
                        std::istringstream iss( mp_tiles );
                        std::string line;
                        std::vector<point> cand;
                        int gen = 0;
                        if( std::getline( iss, line ) ) {
                            try {
                                gen = std::stoi( line );
                            } catch( ... ) {
                                gen = 0;
                            }
                        }
                        while( std::getline( iss, line ) ) {
                            int dx = 0;
                            int dy = 0;
                            if( std::sscanf( line.c_str(), "%d %d", &dx, &dy ) == 2 ) {
                                cand.emplace_back( dx, dy );
                            }
                        }
                        if( gen != 0 && !cand.empty() ) {
                            mp_pick_gen = gen;
                            mp_pick_tiles = std::move( cand );
                            mp_pick_sel = 0;
                            mp_pick_tiles_active = true;
                            mp_tlog( string_format( "picktile: %d candidates gen=%d",
                                                    static_cast<int>( mp_pick_tiles.size() ), gen ) );
                        }
                    }
                }
                {
                    std::string mp_cj;
                    if( netplay::client_character_json( mp_cj ) ) {
                        mp_char_json = std::move( mp_cj );
                        mp_char_json_cache = mp_char_json;
                    }
                }
                {
                    std::string mp_ai;
                    if( netplay::client_aim_info( mp_ai ) ) {
                        mp_aim_text = std::move( mp_ai );
                    }
                }
                // Events for the client's own log.
                std::string mp_ev_text;
                int mp_ev_type = 0;
                while( netplay::client_take_event( mp_ev_text, mp_ev_type ) ) {
                    if( mp_ev_type == netplay::EVENT_DEATH ) {
                        mp_dead = true;
                        mp_log_add( netplay::format_event_text( mp_ev_text ), mp_ev_type );
                        continue;
                    }
                    // DDA MP v4.0a-176: the host reports that our avatar walked
                    // into another player. Open the interaction menu instead of
                    // logging the payload as a message.
                    if( mp_ev_type == netplay::EVENT_PLAYER ) {
                        const std::string::size_type sep = mp_ev_text.find( '\x1f' );
                        const std::string p_name = sep == std::string::npos
                                                   ? mp_ev_text : mp_ev_text.substr( 0, sep );
                        const std::string p_act = sep == std::string::npos
                                                  ? std::string() : mp_ev_text.substr( sep + 1 );
                        mp_run_player_interact( p_name, p_act );
                        continue;
                    }
                    // DDA MP v4.0a-177: the host is the authority on whether
                    // we are helping; reset the stop-confirmation flag when it
                    // ends the assistance (finished task, walked away, refused).
                    if( mp_ev_type == netplay::EVENT_HELP ) {
                        mp_client_helping = mp_ev_text == "on";
                        mp_inv_log( "help state: " + mp_ev_text );
                        continue;
                    }
                    // DDA MP v4.0a-188: a common NPC in the target tile opens
                    // the inspection menu; payload is name\x1fdx\x1fdy.
                    if( mp_ev_type == netplay::EVENT_NPC ) {
                        const std::string::size_type s1 = mp_ev_text.find( '\x1f' );
                        const std::string::size_type s2 = s1 == std::string::npos
                                                          ? std::string::npos
                                                          : mp_ev_text.find( '\x1f', s1 + 1 );
                        const std::string p_name = s1 == std::string::npos
                                                   ? mp_ev_text : mp_ev_text.substr( 0, s1 );
                        int ndx = 0;
                        int ndy = 0;
                        if( s2 != std::string::npos ) {
                            ndx = std::atoi( mp_ev_text.substr( s1 + 1, s2 - s1 - 1 ).c_str() );
                            ndy = std::atoi( mp_ev_text.substr( s2 + 1 ).c_str() );
                        }
                        mp_run_npc_interact( p_name, ndx, ndy );
                        continue;
                    }
                    // DDA MP v4.0a-189: one dialogue step from the host.
                    if( mp_ev_type == netplay::EVENT_DIALOGUE ) {
                        mp_run_dialogue( mp_ev_text );
                        continue;
                    }
                    // DDA MP v4.0a-191: mission offers / journal.
                    if( mp_ev_type == netplay::EVENT_MISSION_OFFERS ) {
                        mp_run_mission_offers( mp_ev_text );
                        continue;
                    }
                    if( mp_ev_type == netplay::EVENT_MISSION_JOURNAL ) {
                        mp_run_mission_journal( mp_ev_text );
                        continue;
                    }
                    if( mp_ev_type == netplay::EVENT_TRADE_NPC ) {
                        mp_run_native_trade( mp_ev_text );
                        continue;
                    }
                    if( mp_ev_type == netplay::EVENT_MISSION_NATIVE ) {
                        mp_run_native_missions( mp_ev_text );
                        continue;
                    }
                    if( mp_ev_type == netplay::EVENT_MISSION_TURNIN ) {
                        mp_run_mission_turnins( mp_ev_text );
                        continue;
                    }
                    if( mp_ev_type == netplay::EVENT_TRADE_LIST ) {
                        mp_run_trade( mp_ev_text );
                        continue;
                    }
                    if( mp_ev_type == netplay::EVENT_VEHICLE_INFO ) {
                        mp_run_vehicle_info( mp_ev_text );
                        continue;
                    }
                    if( mp_ev_type == netplay::EVENT_VEHICLE_PARTS ) {
                        mp_run_vehicle_parts( mp_ev_text );
                        continue;
                    }
                    if( mp_ev_type == netplay::EVENT_VEHICLE_MENU ) {
                        mp_run_vehicle_menu( mp_ev_text );
                        continue;
                    }
                    if( mp_ev_type == netplay::EVENT_VEHICLE_ENGINE_MENU ) {
                        mp_run_vehicle_engine_menu( mp_ev_text );
                        continue;
                    }
                    if( mp_ev_type == netplay::EVENT_ZONES ) {
                        mp_run_zones( mp_ev_text );
                        continue;
                    }
                    mp_log_add( netplay::format_event_text( mp_ev_text ), mp_ev_type );
                }
                if( mp_dead ) {
                    mp_dead = false;
                    // DDA MP v4.0a-216: the single-player death screen, then
                    // a fresh character for this nick — same session, no
                    // reconnect. The host keeps serving the other sessions.
                    const char *test_auto = std::getenv( "DDA_MP_TEST_AVATAR_AUTO" );
                    const bool headless = test_auto != nullptr && test_auto[0] != '\0'
                                          && std::string( test_auto ) != "0";
                    if( headless ) {
                        mp_inv_log( "death: screens skipped (headless)" );
                    } else {
                        Messages::display_messages();
                        show_scores_ui();
                    }
                    avatar &dead_pc = get_avatar();
                    dead_pc = avatar();
                    mp_native_avatar_ready = false;
                    if( mp_session_nick.empty() ||
                        !run_avatar_join_flow( mp_session_nick ) ) {
                        // Creation cancelled or refused: leave like before.
                        voluntary_quit = true;
                        break;
                    }
                    mp_have_picture = false;
                    netplay::client_request_snapshot();
                    continue;
                }
            }
#if defined(TILES)
            // DDA MP v3.9: service any queued renderer-recovery work before
            // drawing. The game's own loop does this per tick and inside the
            // input pump; the view loop previously relied on the input pump
            // alone, so frames queued during the fat-client load stayed
            // undelivered until the first keypress.
            drain_renderer_recovery();
            // Clear stale UI remnants (e.g. debug-prompt text no window
            // repaints) before the windows redraw into a clean buffer.
            if( tiles_backend != nullptr && netplay::tiles_replay_enabled() ) {
                netplay::tiles_backend_clear_screen( tiles_backend );
            }
#endif
            // Ask for the current picture until the host answers once.
            mp_request_picture();

            // DDA MP v3.9: redraw() MUST run every iteration. The per-frame
            // clear_screen bumps the curses render epoch and invalidates all
            // ui adaptors; redraw() regenerates the registered windows here,
            // right before the tileset canvas stamps over them (that covered
            // form is proven stable). Removing it made the invalidated
            // windows repaint at random moments inside the input pump -
            // the screen alternated between stamped tiles and the cleared
            // black buffer (the observed flicker).
            // DDA MP v4.1: keep the UI redraw and the tileset canvas inside one
            // display-buffer scope. Previously each pass opened its own scope;
            // two bind/unbind cycles per iteration left the presented buffer on
            // a frame boundary, which flickered for a frame and stuck on the
            // wrong buffer once mouse motion changed the timing.
            // DDA MP v4.2: apply the avatar/creature mirrors before the UI
            // redraw. Their deserialization touches UI caches; doing it between
            // the window draw and the present cleared the whole frame.
            {
                // The character mirror is state, not rendering: keep g->u in
                // sync even on the legacy ascii path so the inventory and the
                // @ menu run on the same character as the native sidebar.
                static const bool mp_avatar_on = []() {
                    const char *v = std::getenv( "DDA_MP_NATIVE_AVATAR" );
                    return v == nullptr || v[0] == '\0' || std::string( v ) != "0";
                }();
                if( mp_avatar_on ) {
                    mp_native_apply_avatar_json();
                }
            }
            // DDA MP v4.0a-369/374: apply on-demand full item/vehicle JSON
            // before the next UI/snapshot pass.
            mp_native_apply_item_json();
            mp_native_apply_vehicle_json_responses();
            if( mp_native_render_enabled() ) {
                mp_draw_native_sidebar_bg();
                // DDA MP v4.0a-248: queue the tileset overlays before the UI
                // draw. They used to be queued after it, so a static frame
                // (no camera/snapshot change) never showed the pickup
                // highlight, the cursor or the streamed vehicle parts until
                // the map happened to redraw (e.g. after pressing x).
                if( mp_pick_tiles_active ) {
                    map &mp_ph0 = get_map();
                    const tripoint_bub_ms mp_pav0 = get_avatar().pos_bub();
                    for( const point &c : mp_pick_tiles ) {
                        const tripoint_bub_ms mp_hp0( mp_pav0.x() + c.x, mp_pav0.y() + c.y,
                                                      mp_pav0.z() );
                        if( mp_ph0.inbounds( mp_hp0 ) ) {
                            g->draw_highlight( mp_hp0 );
                        }
                    }
                } else if( mp_examine_prompt ) {
                    mp_queue_examine_highlights();
                }
                mp_queue_native_vparts();
                mp_queue_native_cursor( snapshot() );
            }
            ui_manager::redraw();
            // DDA MP v4.0a-251: the UI pass may or may not redraw the terrain
            // window, and a static frame never marks it dirty. Re-queue the
            // pickup/examine highlight and draw the map here, after the UI pass,
            // so the brackets actually reach the screen while the host is idle.
            if( mp_native_render_enabled() &&
                ( mp_pick_tiles_active || mp_examine_prompt ) ) {
                if( mp_pick_tiles_active ) {
                    map &mp_ph1 = get_map();
                    const tripoint_bub_ms mp_pav1 = get_avatar().pos_bub();
                    for( const point &c : mp_pick_tiles ) {
                        const tripoint_bub_ms mp_hp1( mp_pav1.x() + c.x, mp_pav1.y() + c.y,
                                                      mp_pav1.z() );
                        if( mp_ph1.inbounds( mp_hp1 ) ) {
                            g->draw_highlight( mp_hp1 );
                        }
                    }
                } else {
                    mp_queue_examine_highlights();
                }
                mp_force_terrain_redraw();
            }

            // DDA MP test hook: walk N times without touching the OS window.
            // It uses the same client_send_keys path as a real key, so the
            // desktop focus never has to be stolen for automated runs. Kept
            // outside the "new snapshot" branch: while the host round gate
            // waits for this client's order it publishes no new pictures, and
            // a hook inside that branch could never send the order it waits
            // for.
            if( const char *test_move = std::getenv( "DDA_MP_TEST_CLIENT_MOVE" );
                test_move != nullptr && test_move[0] != '\0' ) {
                static int mp_test_moves_left = std::atoi( test_move );
                static const int mp_test_move_code = []() {
                    const char *dir = std::getenv( "DDA_MP_TEST_CLIENT_MOVE_DIR" );
                    const int code = dir != nullptr && dir[0] != '\0' ? std::atoi( dir ) : 2;
                    return code == 1 || code == 3 || code == 4 ? code : 2;
                }();
                static const bool mp_test_move_cycle = []() {
                    const char *dir = std::getenv( "DDA_MP_TEST_CLIENT_MOVE_DIR" );
                    return dir != nullptr && std::string( dir ) == "cycle";
                }();
                static int mp_test_cycle_index = 0;
                static auto mp_test_last_move =
                    std::chrono::steady_clock::now() - std::chrono::seconds( 10 );
                const auto mp_test_now = std::chrono::steady_clock::now();
                if( mp_test_moves_left > 0 &&
                    mp_test_now - mp_test_last_move > std::chrono::seconds( 2 ) ) {
                    mp_test_last_move = mp_test_now;
                    --mp_test_moves_left;
                    int step_code = mp_test_move_code;
                    if( mp_test_move_cycle ) {
                        // 6 steps per direction: E, S, W, N, then repeat.
                        static const int cycle[4] = { 2, 4, 1, 3 };
                        step_code = cycle[( mp_test_cycle_index / 6 ) % 4];
                        ++mp_test_cycle_index;
                    }
                    key_event test_ke;
                    test_ke.code = static_cast<uint32_t>( step_code );
                    client_send_keys( { test_ke } );
                    mp_tlog( string_format( "test: synthetic step %d", step_code ) );
                }
            }

            // DDA MP test hook: ask the same NPC for the turn-in list a few
            // seconds after the auto-accepted mission exists.
            if( const char *auto_turnin = std::getenv( "DDA_MP_TEST_TURNIN_AUTO" );
                auto_turnin != nullptr && auto_turnin[0] != '\0' ) {
                static bool mp_test_turnin_asked = false;
                const auto mp_turnin_now = std::chrono::steady_clock::now();
                if( !mp_test_turnin_asked &&
                    mp_test_mission_accepted.time_since_epoch().count() != 0 &&
                    mp_turnin_now - mp_test_mission_accepted >
                    std::chrono::seconds( 5 ) ) {
                    mp_test_turnin_asked = true;
                    netplay::client_send_intent(
                        "mission_turnin_list", 0,
                        { mp_mission_dx, mp_mission_dy } );
                    mp_inv_log( "test: turnin list auto" );
                }
            }

            bool mp_canvas_ok = false;
            snapshot snap;
            // DDA MP v4.1: never present a frame without the sprite payload if
            // the previous one had it. The host omits the optional tile array on
            // some snapshots; drawing the ASCII/black grid for that one frame is
            // exactly the flash seen while the screen is busy. Reuse the last
            // tile payload until a fresh one arrives.
            static std::vector<tile_cell> mp_tiles_cache;
            static int mp_tiles_w = 0;
            static int mp_tiles_h = 0;
            if( client_receive( snap ) && snap.width > 0 && snap.height > 0
                && snap.width <= SNAP_MAX && snap.height <= SNAP_MAX
                && snap.cells.size() == static_cast<size_t>( snap.width ) * snap.height ) {
                if( !snap.tiles.empty() &&
                    snap.tiles.size() == static_cast<size_t>( snap.width ) * snap.height ) {
                    mp_tiles_cache = snap.tiles;
                    mp_tiles_w = snap.width;
                    mp_tiles_h = snap.height;
                } else if( mp_tiles_w == snap.width && mp_tiles_h == snap.height &&
                           mp_tiles_cache.size() == snap.cells.size() ) {
                    snap.tiles = mp_tiles_cache;
                }
                // DDA MP v4.0a-253: the origin/view offsets ride the optional
                // tile extension. When the host omits it, reuse the cached
                // origin as well; otherwise the client jumps to world 0,0 for
                // a frame (black map, cleared car cache) until the next frame.
                static int mp_tiles_ox = 0;
                static int mp_tiles_oy = 0;
                static int mp_tiles_oz = 0;
                static int mp_tiles_vdx = 0;
                static int mp_tiles_vdy = 0;
                static bool mp_tiles_has_origin = false;
                if( snap.has_origin ) {
                    mp_tiles_ox = snap.origin_x;
                    mp_tiles_oy = snap.origin_y;
                    mp_tiles_oz = snap.origin_z;
                    mp_tiles_vdx = snap.view_dx;
                    mp_tiles_vdy = snap.view_dy;
                    mp_tiles_has_origin = true;
                } else if( mp_tiles_has_origin ) {
                    snap.has_origin = true;
                    snap.origin_x = mp_tiles_ox;
                    snap.origin_y = mp_tiles_oy;
                    snap.origin_z = mp_tiles_oz;
                    snap.view_dx = mp_tiles_vdx;
                    snap.view_dy = mp_tiles_vdy;
                }
                // Dimensions feed the canvas centering below even without the
                // ASCII window. A valid picture also stops the snapshot
                // request loop above.
                mp_have_picture = true;
                if( snap.has_origin ) {
                    mp_origin_x = snap.origin_x;
                    mp_origin_y = snap.origin_y;
                    mp_origin_z = snap.origin_z;
                    mp_have_origin = true;
                }
                if( mp_throw_active ) {
                    mp_aim_w = snap.width;
                    mp_aim_h = snap.height;
                    mp_aim_view_dx = snap.view_dx;
                    mp_aim_view_dy = snap.view_dy;
                    mp_aim_flags.assign( static_cast<size_t>( snap.width ) * snap.height, 0 );
                    mp_aim_critters.assign( static_cast<size_t>( snap.width ) * snap.height,
                                            std::string() );
                    mp_aim_light.assign( static_cast<size_t>( snap.width ) * snap.height, 0 );
                    mp_aim_badges.assign( static_cast<size_t>( snap.width ) * snap.height, 0 );
                    mp_aim_glyphs.assign( static_cast<size_t>( snap.width ) * snap.height, 0 );
                    for( size_t ci = 0; ci < snap.tiles.size() &&
                         ci < mp_aim_critters.size(); ci++ ) {
                        mp_aim_critters[ci] = snap.tiles[ci].critter;
                        mp_aim_light[ci] = static_cast<int>( snap.tiles[ci].light );
                        mp_aim_badges[ci] = snap.tiles[ci].critter_badge;
                    }
                    for( size_t ci = 0; ci < snap.cells.size() && ci < mp_aim_glyphs.size(); ci++ ) {
                        mp_aim_glyphs[ci] = snap.cells[ci].glyph;
                    }
                    if( snap.tiles.size() == snap.cells.size() ) {
                        for( size_t ti = 0; ti < snap.tiles.size(); ti++ ) {
                            mp_aim_flags[ti] = snap.tiles[ti].flags;
                        }
                    }
                    mp_client_aim_recalc();
                }
                ensure_window( snap.width, snap.height );
                // DDA MP diag: when did the client actually adopt a picture
                // (signature of a few cells tells changed frames apart).
                if( mp_netplay_diag_on() ) {
                    static int mp_rx_count = 0;
                    static std::size_t mp_last_hash = 0;
                    std::size_t mp_hash = 1469598103934665603ull;
                    for( const cell &cc : snap.cells ) {
                        mp_hash ^= static_cast<std::size_t>( cc.glyph );
                        mp_hash *= 1099511628211ull;
                        mp_hash ^= static_cast<std::size_t>( cc.color );
                        mp_hash *= 1099511628211ull;
                    }
                    if( mp_rx_count < 400 && mp_hash != mp_last_hash ) {
                        mp_last_hash = mp_hash;
                        ++mp_rx_count;
                        const long long wms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  std::chrono::system_clock::now().time_since_epoch() ).count();
                        mp_tlog( string_format( "cli snap wms=%lld #%d hash=%llx tiles=%zu",
                                                wms, mp_rx_count,
                                                static_cast<unsigned long long>( mp_hash ),
                                                snap.tiles.size() ) );
                    }
                }
                if( mp_ascii_debug ) {
                    werase( win );
                    draw_border( win, c_white, netplay::fork_text( "Cata server" ) );

                    for( int y = 0; y < snap.height; y++ ) {
                        for( int x = 0; x < snap.width; x++ ) {
                            const cell &c = snap.cells[y * snap.width + x];
                            mvwputch( win, point( 1 + x, 1 + y ),
                                      decode_cell_color( c.color ),
                                      static_cast<int>( c.glyph ) );
                        }
                    }
                    // Status line rides the bottom border row.
                    if( !snap.status_line.empty() ) {
                        std::string s = snap.status_line;
                        if( static_cast<int>( s.size() ) > cur_w ) {
                            s.resize( cur_w );
                        }
                        mvwprintz( win, point( 1, cur_h + 1 ), c_yellow, s );
                    }
                    wnoutrefresh( win );
                }

#if defined(TILES)
                // Tileset replay: draw the sprite payload on top of the fresh
                // ascii frame. Any failure here (renderer state, missing
                // tileset, exception...) must never kill the session: the
                // ascii frame underneath stays valid, so on error we drop the
                // tileset backend permanently and continue ascii-only.
                if( !snap.tiles.empty() && snap.tiles.size() == snap.cells.size()
                    && netplay::tiles_replay_enabled() ) {
                    try {
                        if( font_px_w == 0 ) {
                            netplay::tiles_backend_font_size( font_px_w, font_px_h );
                        }
                        if( tiles_backend == nullptr ) {
                            // DDA MP fat client: normally already loaded in
                            // show_join_dialog / before reconnect; this call
                            // is idempotent and covers a late-arriving WELCOME.
                            fat_client_load_data();
                            mp_tlog( "tiles: creating backend..." );
                            tiles_backend = netplay::tiles_backend_create();
                            mp_tlog( tiles_backend != nullptr ? "tiles: create ok"
                                      : "tiles: create FAILED (backend nil)" );
                        }
                        int tw = 0;
                        int th = 0;
                        if( tiles_backend != nullptr ) {
                            netplay::tiles_backend_tile_size( tiles_backend, tw, th );
                        }
                        // DDA MP v4.0a-241: the native path draws with the game
                        // tileset itself, whose pixel size follows the zoom.
                        if( mp_native_render_enabled() && tilecontext != nullptr ) {
                            tw = tilecontext->get_tile_width();
                            th = tilecontext->get_tile_height();
                        }
                        if( tiles_backend != nullptr && tw > 0 && th > 0
                            && font_px_w > 0 && font_px_h > 0 ) {
                            // Center the sprite canvas on the window's interior
                            // (the same place the ascii grid and the host avatar
                            // sit). The pivot cell is the host avatar's cell.
                            int dest_x = 0;
                            int dest_y = 0;
                            mp_native_compute_canvas( snap.width, snap.height, tw, th,
                                                      font_px_w, font_px_h, dest_x, dest_y );
                            const int canvas_w = snap.width * tw;
                            const int canvas_h = snap.height * th;
                            constexpr int PIVOT = 32; // inside the 48-tile bubble
                            // DDA MP v4.0a-4: feed the streamed absolute origin
                            // so sprite variant seeds are world-stable.
                            netplay::tiles_backend_set_origin( tiles_backend,
                                                               snap.origin_x, snap.origin_y,
                                                               snap.origin_z, snap.has_origin );
                            if( mp_native_render_enabled() ) {
                                // DDA MP v4.2: native path. Mirror the map and
                                // mark the terrain window dirty; the map itself
                                // is drawn by curses_drawwindow ->
                                // cata_tiles::draw during the regular present.
                                mp_native_apply_snapshot( snap );
                                mp_native_setup_terrain_window( snap.width, snap.height,
                                                                dest_x, dest_y, tw, th,
                                                                font_px_w, font_px_h );
                                mp_canvas_ok = true;
                            } else if( netplay::tiles_backend_begin( tiles_backend, dest_x, dest_y,
                                    canvas_w, canvas_h, PIVOT, PIVOT ) ) {
                                mp_canvas_ok = true;
                                mp_frame_trace( "begin ok" );
                                // DDA MP v4.2: draw the frame with the game's
                                // own renderer over the map mirror. When it
                                // succeeds the replay pass only adds the
                                // pre-resolved creature overlays; terrain,
                                // items and lighting come from cata_tiles.
                                const bool mp_native = mp_native_render_enabled() &&
                                                       mp_native_draw_map( tiles_backend, snap, dest_x, dest_y, tw, th );
                                // DDA MP debug: sizes of the snapshot feeding
                                // this frame (the light prepass and the draw
                                // loops both iterate snap.width/height and
                                // tile the tiles vector with that stride).
                                mp_tlog( string_format(
                                             "snap #%d w=%d h=%d tiles=%zu",
                                             trace_frames, snap.width, snap.height,
                                             snap.tiles.size() ) );
                                static int mp_skip_log_frames = 0;
                                auto mp_trace_frame_early = [&]() {
                                    return mp_skip_log_frames < 2;
                                };
                                if( mp_trace_frame_early() ) {
                                    ++mp_skip_log_frames;
                                }
                                static int trace_draws = 0;
                                auto trace_draw = [&]( int kind, const char *id ) {
                                    if( trace_draws < 400 ) {
                                        ++trace_draws;
                                        mp_tlog( string_format( "draw #%d kind=%d id=%s",
                                                              trace_draws, kind, id ) );
                                    }
                                };
                                // DDA MP: prepass - stream every cell's
                                // light texel color (the host's own
                                // smooth-lighting values), then bind the lit
                                // frame so the sprites take the real GPU lit
                                // path (same gray/tone/colored-light/memory
                                // formulas as the host's own renderer).
                                // Cells without valid light bytes (host
                                // without smooth lighting) leave the classic
                                // fallback on.
                                for( int y = 0; y < snap.height; y++ ) {
                                    for( int x = 0; x < snap.width; x++ ) {
                                        const tile_cell &t = snap.tiles[y * snap.width + x];
                                        if( !( t.flags & 16 ) ) {
                                            // DDA MP debug: count the cells the
                                            // prepass skips (no valid light
                                            // bytes) for the first frames, so
                                            // the skip pattern can be checked
                                            // cell for cell.
                                            if( mp_trace_frame_early() ) {
                                                mp_tlog( string_format(
                                                             "skip w=%d h=%d y=%d x=%d flags=%d",
                                                             snap.width, snap.height, y, x,
                                                             static_cast<int>( t.flags ) ) );
                                            }
                                            continue;
                                        }
                                        netplay::tiles_backend_set_cell_light(
                                            tiles_backend, x - snap.width / 2,
                                            y - snap.height / 2,
                                            static_cast<int>( t.light ),
                                            t.light_r, t.light_g, t.light_b,
                                            ( t.flags & 8 ) != 0,
                                            ( t.flags & 32 ) != 0 );
                                    }
                                }
                                const bool mp_light_ok = netplay::tiles_backend_enable_lighting(
                                        tiles_backend, snap.width, snap.height );
                                mp_frame_trace( mp_light_ok ? "begin ok (lit)"
                                                : "begin ok (classic light)" );
                                for( int y = 0; y < snap.height; y++ ) {
                                    for( int x = 0; x < snap.width; x++ ) {
                                        const tile_cell &t = snap.tiles[y * snap.width + x];
                                        if( t.ter.empty() && t.furn.empty() && t.trap.empty() &&
                                            t.critter.empty() && t.item.empty() &&
                                            t.vpart.empty() && !( t.flags & 1 ) ) {
                                            continue;
                                        }
                                        // DDA MP: pass the cell's real lit_level -
                                        // the lit frame (or, in the fallback, the
                                        // overlay below) replicas the host's light.
                                        const int mp_lit = static_cast<int>( t.light );
                                        if( !mp_native && !t.ter.empty() ) {
                                            trace_draw( 0, t.ter.c_str() );
                                            netplay::tiles_backend_draw( tiles_backend, 0,
                                                    t.ter.c_str(), "", x - snap.width / 2,
                                                    y - snap.height / 2, mp_lit,
                                                    static_cast<int>( t.ter_sub ),
                                                    static_cast<int>( t.ter_rot ) );
                                        }
                                        if( !mp_native && !t.trap.empty() ) {
                                            trace_draw( 5, t.trap.c_str() );
                                            netplay::tiles_backend_draw( tiles_backend, 5,
                                                    t.trap.c_str(), "", x - snap.width / 2,
                                                    y - snap.height / 2, mp_lit, 0, 0 );
                                        }
                                        if( !mp_native && !t.furn.empty() ) {
                                            if( t.furn.rfind( "vp_", 0 ) == 0 ) {
                                                // Legacy (pre-v3.3) vehicle part
                                                // carried in the furniture slot:
                                                // same treatment as t.vpart.
                                                std::string vp_id = t.furn;
                                                std::string vp_variant;
                                                const size_t sep = vp_id.find( '#' );
                                                if( sep != std::string::npos ) {
                                                    vp_variant = vp_id.substr( sep + 1 );
                                                    vp_id.resize( sep );
                                                }
                                                trace_draw( 4, vp_id.c_str() );
                                                netplay::tiles_backend_draw( tiles_backend, 4,
                                                        vp_id.c_str(), vp_variant.c_str(),
                                                        x - snap.width / 2, y - snap.height / 2,
                                                        mp_lit,
                                                        static_cast<int>( t.furn_sub ),
                                                        static_cast<int>( t.furn_rot ) );
                                            } else {
                                                trace_draw( 1, t.furn.c_str() );
                                                netplay::tiles_backend_draw( tiles_backend, 1,
                                                        t.furn.c_str(), "", x - snap.width / 2,
                                                        y - snap.height / 2, mp_lit,
                                                        static_cast<int>( t.furn_sub ),
                                                        static_cast<int>( t.furn_rot ) );
                                            }
                                        }
                                        // DDA MP v3.9.1: tileset item-layer
                                        // sprites first - draw_field_or_item
                                        // draws the "layering.json" layers
                                        // (sink dishes, cupboard clutter...)
                                        // before the plain top item.
                                        if( !mp_native ) for( const tile_item_layer &l : t.item_layers ) {
                                            trace_draw( 2, l.sprite.c_str() );
                                            netplay::tiles_backend_draw( tiles_backend, 2,
                                                    l.sprite.c_str(), "", x - snap.width / 2,
                                                    y - snap.height / 2, mp_lit, 0, 0, false,
                                                    l.variant.c_str(),
                                                    static_cast<int>( l.dx ),
                                                    static_cast<int>( l.dy ) );
                                        }
                                        if( !mp_native && !t.item.empty() && !t.item_skip_top ) {
                                            trace_draw( 2, t.item.c_str() );
                                            // v3.9.1: the itype variant the host
                                            // drew this item with (see tile_cell).
                                            netplay::tiles_backend_draw( tiles_backend, 2,
                                                    t.item.c_str(), "", x - snap.width / 2,
                                                    y - snap.height / 2, mp_lit, 0, 0,
                                                    false, t.item_variant.c_str() );
                                        }
                                        if( !mp_native && !t.vpart.empty() ) {
                                            // Tileset id keeps the variant in
                                            // "vp_{id}#{variant}" form; the
                                            // vehicle-part path expects the
                                            // variant separately.
                                            std::string vp_id = t.vpart;
                                            std::string vp_variant;
                                            const size_t sep = vp_id.find( '#' );
                                            if( sep != std::string::npos ) {
                                                vp_variant = vp_id.substr( sep + 1 );
                                                vp_id.resize( sep );
                                            }
                                            trace_draw( 4, vp_id.c_str() );
                                            netplay::tiles_backend_draw( tiles_backend, 4,
                                                    vp_id.c_str(), vp_variant.c_str(),
                                                    x - snap.width / 2, y - snap.height / 2,
                                                    mp_lit,
                                                    static_cast<int>( t.vpart_sub ),
                                                    static_cast<int>( t.vpart_rot ) );
                                        }
                                        if( !t.critter.empty() ) {
                                            const int kind = ( t.critter.rfind( "player_", 0 ) == 0 ||
                                                               t.critter.rfind( "npc_", 0 ) == 0 ) ? 6 : 3;
                                            // DDA MP v3.8: facing flip and the
                                            // clothing/effect overlays the host
                                            // renderer draws (draw_entity_with_overlays
                                            // facts streamed per cell). -2 means no
                                            // facing: draw the static sprite like before.
                                            const int rot = t.critter_rot == -1 ? -1 :
                                                            t.critter_rot == 0 ? 0 : 0;
                                            {
                                                static int mp_cdraw_cnt = 0;
                                                if( mp_cdraw_cnt < 150 ) {
                                                    ++mp_cdraw_cnt;
                                                    mp_tlog( string_format(
                                                                 "CD n=%d y=%d x=%d kind=%d id=%s rot=%d badge=%d ovl=%s",
                                                                 mp_cdraw_cnt, y, x, kind,
                                                                 t.critter.c_str(), rot,
                                                                 static_cast<int>( t.critter_badge ),
                                                                 t.critter_overlays.c_str() ) );
                                                }
                                            }
                                            trace_draw( kind, t.critter.c_str() );
                                            netplay::tiles_backend_draw( tiles_backend, kind,
                                                    t.critter.c_str(), "", x - snap.width / 2,
                                                    y - snap.height / 2, mp_lit, 0, rot );
                                            if( !t.critter_overlays.empty() ) {
                                                std::string ov = t.critter_overlays;
                                                size_t sep;
                                                while( ( sep = ov.find( ';' ) ) != std::string::npos ) {
                                                    const std::string ovl = ov.substr( 0, sep );
                                                    ov.erase( 0, sep + 1 );
                                                    if( ovl.empty() ) {
                                                        continue;
                                                    }
                                                    trace_draw( 6, ovl.c_str() );
                                                    netplay::tiles_backend_draw( tiles_backend, 6,
                                                            ovl.c_str(), "",
                                                            x - snap.width / 2,
                                                            y - snap.height / 2, mp_lit, 0, rot );
                                                }
                                                if( !ov.empty() ) {
                                                    trace_draw( 6, ov.c_str() );
                                                    netplay::tiles_backend_draw( tiles_backend, 6,
                                                            ov.c_str(), "",
                                                            x - snap.width / 2,
                                                            y - snap.height / 2, mp_lit, 0, rot );
                                                }
                                            }
                                            if( t.critter_badge != 0 ) {
                                                // DDA MP v3.8.1: the attitude icon
                                                // the host paints over the drawn
                                                // critter (draw_critter_at): fixed
                                                // light at LIT, no facing flip.
                                                const Creature::Attitude att = static_cast<Creature::Attitude>(
                                                                                   t.critter_badge >> 1 );
                                                const std::string bid = "overlay_" +
                                                        Creature::attitude_raw_string( att ) +
                                                        ( ( t.critter_badge & 1 ) != 0 ?
                                                          "_sees_player" : "" );
                                                netplay::tiles_backend_draw( tiles_backend, 6,
                                                        bid.c_str(), "", x - snap.width / 2,
                                                        y - snap.height / 2,
                                                        static_cast<int>( lit_level::LIT ), 0, 0,
                                                        true );
                                            }
                                        }
                                        if( !mp_light_ok ) {
                                            netplay::tiles_backend_cell_light( tiles_backend,
                                                    x - snap.width / 2, y - snap.height / 2,
                                                    static_cast<int>( t.light ) );
                                        }
                                        if( t.flags & 2 ) {
                                            // Pile marker: the game also draws the
                                            // highlight_item badge only when a tile
                                            // holds more than one item. Fixed light
                                            // (draw_light::fixed at LIT): bright
                                            // like the host's draw_item_highlight.
                                            trace_draw( 6, "highlight_item" );
                                            netplay::tiles_backend_draw( tiles_backend, 6,
                                                    "highlight_item", "", x - snap.width / 2,
                                                    y - snap.height / 2,
                                                    static_cast<int>( lit_level::LIT ), 0, 0,
                                                    true );
                                        }
                                        if( !t.vpart.empty() && ( t.flags & 4 ) ) {
                                            // Cargo part with items inside: the
                                            // game draws the badge on the part
                                            // tile too (cata_tiles::draw_vpart).
                                            trace_draw( 6, "highlight_item" );
                                            netplay::tiles_backend_draw( tiles_backend, 6,
                                                    "highlight_item", "",
                                                    x - snap.width / 2, y - snap.height / 2,
                                                    static_cast<int>( lit_level::LIT ), 0, 0,
                                                    true );
                                        }
                                        if( t.marker != 0 ) {
                                            // DDA MP v4.0a-2: the avatar's own
                                            // heard-sound "?" - the host places
                                            // it (deterministically) and
                                            // streams the overlay id; drawn
                                            // exactly like the game's own
                                            // draw_footsteps_frame, fixed light
                                            // so it stays readable in the dark.
                                            const std::string mid = t.marker == 2 ? "footstep_above" :
                                                                    t.marker == 3 ? "footstep_below" :
                                                                    "footstep";
                                            trace_draw( 6, mid.c_str() );
                                            netplay::tiles_backend_draw( tiles_backend, 6,
                                                    mid.c_str(), "",
                                                    x - snap.width / 2, y - snap.height / 2,
                                                    static_cast<int>( lit_level::LIT ), 0, 0,
                                                    true );
                                        }
                                    }
                                }
                                // DDA MP v4.0a-42: host target_ui draws its
                                // feedback through the tileset, not ImGui:
                                // "line_trail" sprites along the trajectory and
                                // the "cursor" sprite on the target tile.
                                if( mp_throw_active ||
                                    mp_cursor != mp_cursor_mode::none ) {
                                    const int rdx = mp_throw_active ? mp_throw_dx :
                                                    mp_cursor_dx;
                                    const int rdy = mp_throw_active ? mp_throw_dy :
                                                    mp_cursor_dy;
                                    const int acx = snap.width / 2;
                                    const int acy = snap.height / 2;
                                    int tx = acx + rdx;
                                    int ty = acy + rdy;
                                    if( tx >= 0 && ty >= 0 && tx < snap.width &&
                                        ty < snap.height ) {
                                        int x0 = acx;
                                        int y0 = acy;
                                        const int dxs = std::abs( tx - x0 );
                                        const int dys = std::abs( ty - y0 );
                                        const int sx = x0 < tx ? 1 : -1;
                                        const int sy = y0 < ty ? 1 : -1;
                                        int err = dxs - dys;
                                        while( x0 != tx || y0 != ty ) {
                                            const int e2 = 2 * err;
                                            if( e2 > -dys ) {
                                                err -= dys;
                                                x0 += sx;
                                            }
                                            if( e2 < dxs ) {
                                                err += dxs;
                                                y0 += sy;
                                            }
                                            if( x0 == tx && y0 == ty ) {
                                                break;
                                            }
                                            netplay::tiles_backend_draw(
                                                tiles_backend, 6, "line_trail", "",
                                                x0 - snap.width / 2, y0 - snap.height / 2,
                                                static_cast<int>( lit_level::LIT ), 0, 0,
                                                true );
                                        }
                                        netplay::tiles_backend_draw(
                                            tiles_backend, 6, "cursor", "",
                                            tx - snap.width / 2, ty - snap.height / 2,
                                            static_cast<int>( lit_level::LIT ), 0, 0, true );
                                    }
                                }
                                if( mp_pick_tiles_active ) {
                                    // The host's own choose_adjacent_highlight
                                    // marks every candidate with the tileset's
                                    // "highlight" overlay (cata_tiles::
                                    // draw_highlight uses the same id). Draw it
                                    // on all of them, not just one cursor.
                                    for( const point &c : mp_pick_tiles ) {
                                        netplay::tiles_backend_draw(
                                            tiles_backend, 6, "highlight", "",
                                            c.x, c.y,
                                            static_cast<int>( lit_level::LIT ), 0, 0, true );
                                    }
                                } else if( mp_examine_prompt ) {
                                    map &mp_xh = get_map();
                                    const tripoint_bub_ms mp_xav = get_avatar().pos_bub();
                                    for( int dy = -1; dy <= 1; ++dy ) {
                                        for( int dx = -1; dx <= 1; ++dx ) {
                                            const tripoint_bub_ms p( mp_xav.x() + dx, mp_xav.y() + dy,
                                                                     mp_xav.z() );
                                            if( mp_xh.inbounds( p ) &&
                                                !mp_xh.impassable_field_at( p ) &&
                                                can_examine_at( mp_xh, p, mp_examine_pickup ) ) {
                                                netplay::tiles_backend_draw(
                                                    tiles_backend, 6, "highlight", "",
                                                    dx, dy,
                                                    static_cast<int>( lit_level::LIT ), 0, 0, true );
                                            }
                                        }
                                    }
                                }
                                netplay::tiles_backend_end( tiles_backend );
                                // The sidebar/message adaptors were already
                                // redrawn earlier in this same iteration, before
                                // the canvas was stamped. Re-running a full
                                // ui_manager::redraw() here (the old signature
                                // check did that on every sidebar change)
                                // repainted the window background over the just
                                // drawn tiles for one frame - the flicker seen
                                // while input arrives in bursts. Keep the frame
                                // single-pass: adaptors first, canvas last.
                                mp_frame_trace( "end ok" );
                            }
                        }
                    } catch( const std::exception &err ) {
                        mp_tlog( std::string( "tiles: EXCEPTION " ) + err.what() );
                        tiles_destroy();
                    } catch( ... ) {
                        mp_tlog( "tiles: EXCEPTION unknown" );
                        tiles_destroy();
                    }
                }
#endif
            } else {
                // DDA MP v3.9: no valid picture yet - hold a quiet
                // placeholder over the menu instead of flashing it. redraw()
                // above already regenerated the registered windows; the
                // stdscr paint wraps them into the neutral wait screen. Safe
                // here: this iteration paints no tileset canvas.
                werase( catacurses::stdscr );
                mvwprintz( catacurses::stdscr, point( 1, 1 ), c_light_gray,
                           _( "Waiting for the host picture..." ) );
                wnoutrefresh( catacurses::stdscr );
            }

            // DDA MP v4.0a-7: overlay the turn-pacing hint on top of the
            // freshly stamped canvas (the canvas is stamped earlier in this
            // iteration, so the text survives until the present below).
            // DDA MP v4.0a-86: show the long wait state in the same line.
            if( !mp_hint_text.empty() || netplay::long_wait_active() ||
                mp_examine_prompt || mp_pick_tiles_active ) {
                const int mp_hint_w = std::min( TERMX, 48 );
                if( !mp_hint_win ) {
                    mp_hint_win = catacurses::newwin( 1, mp_hint_w,
                                                      point( std::max( 0, ( TERMX - mp_hint_w ) / 2 ), 0 ) );
                }
                werase( mp_hint_win );
                std::string s = mp_examine_prompt ? mp_examine_text : mp_hint_text;
                if( mp_pick_tiles_active ) {
                    s = string_format( _( "%s (Direction button or mouse)" ),
                                       _( "Pick up items where?" ) );
                }
                if( netplay::long_wait_active() ) {
                    s = _( "Long wait mode is on" );
                    if( !mp_hint_text.empty() ) {
                        s += "  " + mp_hint_text;
                    }
                }
                if( static_cast<int>( s.size() ) > mp_hint_w ) {
                    s.resize( mp_hint_w );
                }
                mvwprintz( mp_hint_win, point( 0, 0 ),
                           netplay::long_wait_active() ? c_light_green : c_yellow, s );
                wnoutrefresh( mp_hint_win );
            }

            // DDA MP v4.0a-147: adopt the host's panel layout before the
            // native sidebar is built, so its height and the log start row
            // match the host instead of the client's local panel options.
            {
                static std::string mp_applied_panel_layout;
                std::string mp_host_layout;
                if( netplay::client_panel_layout( mp_host_layout ) &&
                    mp_host_layout != mp_applied_panel_layout ) {
                    mp_inv_log( string_format( "panels: got len=%d",
                                               static_cast<int>( mp_host_layout.size() ) ) );
                    try {
                        JsonValue jv = json_loader::from_string( mp_host_layout );
                        panel_manager::get_manager().deserialize( jv.get_array() );
                        mp_applied_panel_layout = mp_host_layout;
                        mp_inv_log( "panels: host layout applied" );
                    } catch( ... ) {
                        // Malformed layout: keep the client's own.
                    }
                }
            }
            // DDA MP v4.0a-230: re-queue the terrain window every frame, like
            // the game's own draw loop. It used to be queued only when a new
            // snapshot arrived, so any full UI redraw in between left the
            // sprite layer black. Queued BEFORE the look/aim panel so that
            // panel stays on top of the map.
#if defined(TILES)
            if( mp_have_picture && mp_native_render_enabled() && g->w_terrain ) {
                // DDA MP v4.0a-241: zoom changes the game tileset's pixel size
                // outside the snapshot stream. Re-place the terrain window and
                // the canvas centre at the new tile size right away, otherwise
                // the avatar drifts off-centre until the next snapshot arrives
                // (which may never come while both players stand still).
                if( tilecontext != nullptr && font_px_w > 0 && font_px_h > 0 ) {
                    const int mp_tw = tilecontext->get_tile_width();
                    const int mp_th = tilecontext->get_tile_height();
                    if( mp_tw > 0 && mp_th > 0 &&
                        ( mp_tw != static_cast<int>( mp_canvas_tw ) ||
                          mp_th != static_cast<int>( mp_canvas_th ) ) ) {
                        const int mp_sw = cur_w > 0 ? cur_w : 49;
                        const int mp_sh = cur_h > 0 ? cur_h : 32;
                        int mp_dx = 0;
                        int mp_dy = 0;
                        mp_native_compute_canvas( mp_sw, mp_sh, mp_tw, mp_th,
                                                  font_px_w, font_px_h, mp_dx, mp_dy );
                        mp_native_setup_terrain_window( mp_sw, mp_sh, mp_dx, mp_dy,
                                                        mp_tw, mp_th, font_px_w, font_px_h );
                        if( netplay::mp_diag_enabled() ) {
                            mp_tlog( string_format( "zoom geom tw=%d th=%d cell=%d,%d",
                                                    mp_tw, mp_th, mp_dx, mp_dy ) );
                        }
                    }
                }
                // DDA MP v4.0a-233: the look camera is fully local. The host
                // streams only the on-screen frame, but the client keeps its
                // own map memory (filled from the streamed mem_* fields as it
                // walks), and both the tile renderer and the look panel fall
                // back to that memory outside the avatar's sight - exactly what
                // single player shows for areas the character has seen. So the
                // reticle moves the camera inside the loaded mirror map and no
                // data is requested from the host. Aiming keeps the camera on
                // the character; the reticle moves across the frame instead.
                map &mp_here = get_map();
                const tripoint_bub_ms mp_ab = get_avatar().pos_bub();
                if( mp_cursor == mp_cursor_mode::look ) {
                    // Keep the whole streamed window inside the loaded mirror.
                    const int mp_cam_w = cur_w > 0 ? cur_w : 49;
                    const int mp_cam_h = cur_h > 0 ? cur_h : 32;
                    const int mp_cx = clamp( mp_ab.x() + mp_cursor_dx, mp_cam_w / 2,
                                             MAPSIZE_X - mp_cam_w / 2 - 1 );
                    const int mp_cy = clamp( mp_ab.y() + mp_cursor_dy, mp_cam_h / 2,
                                             MAPSIZE_Y - mp_cam_h / 2 - 1 );
                    mp_cursor_dx = mp_cx - mp_ab.x();
                    mp_cursor_dy = mp_cy - mp_ab.y();
                    g->ter_view_p = tripoint_bub_ms( mp_cx, mp_cy, mp_ab.z() + mp_view_dz );
                } else if( mp_have_origin ) {
                    g->ter_view_p = mp_here.get_bub(
                                        tripoint_abs_ms( mp_origin_x, mp_origin_y, mp_origin_z ) );
                }
                wnoutrefresh( g->w_terrain );
            }
#endif
            // DDA MP v4.0a-115: draw the mirrored sidebar with the game's own
            // panel renderer, after the map so it always sits on top.
            // v4.0a-232: in look/fire mode the whole sidebar belongs to the
            // look window (like the host), so the panels step aside.
            if( mp_native_render_enabled() && mp_cursor == mp_cursor_mode::none &&
                !mp_throw_active ) {
                mp_draw_native_sidebar();
            }
            // ImGui pass on top of the map and the native panels: message log,
            // minimap and the character-sheet fallback.
            netplay::overlay_begin();
            // While looking/aiming the whole sidebar belongs to the look
            // window (the host does the same); skip the client log/minimap so
            // their ImGui layer cannot paint over the native look panel.
            if( mp_cursor == mp_cursor_mode::none && !mp_throw_active ) {
                mp_draw_sidebar_overlay();
            }
            mp_draw_cursor_info( snap );
            if( mp_throw_active ) {
                mp_draw_aim_panel();
            }
            // DDA MP v4.0a-234: the native renderer uses the tileset's own
            // "cursor" sprite through game::draw_cursor, exactly like the
            // host's draw_look_around_cursor. The ImGui brackets are only for
            // the replay backend (two outlines at once looked different from
            // the host).
            if( mp_native_render_enabled() ) {
                // DDA MP v4.0a-237: the pickup-tile chooser marks every
                // candidate with the tileset's "highlight" sprite, exactly like
                // the host's choose_adjacent_highlight. The replay path had
                // this; the native path did not, so the client showed the menu
                // over unhighlighted tiles.
                if( mp_pick_tiles_active ) {
                    map &mp_ph = get_map();
                    const tripoint_bub_ms mp_pav = get_avatar().pos_bub();
                    if( netplay::mp_diag_enabled() ) {
                        static int mp_hl_log = 0;
                        if( mp_hl_log < 3 ) {
                            ++mp_hl_log;
                            mp_inv_log( string_format( "picktile: highlight %d tiles at av %d,%d",
                                                       static_cast<int>( mp_pick_tiles.size() ),
                                                       mp_pav.x(), mp_pav.y() ) );
                        }
                    }
                    for( const point &c : mp_pick_tiles ) {
                        const tripoint_bub_ms mp_hp( mp_pav.x() + c.x, mp_pav.y() + c.y,
                                                     mp_pav.z() );
                        if( mp_ph.inbounds( mp_hp ) ) {
                            // Exactly the host: choose_adjacent_highlight draws
                            // the tileset's own "highlight" sprite, nothing else.
                            g->draw_highlight( mp_hp );
                        }
                    }
                } else if( mp_examine_prompt ) {
                    // v4.0a-331: choose_adjacent_highlight for examine.
                    mp_queue_examine_highlights();
                }
                // DDA MP v4.0a-239: the item lists are applied to the mirror
                // map, so the game's own renderer draws items, layers, the pile
                // badge and the revival indicator itself.
                // DDA MP v4.0a-244: draw the streamed vehicle parts through the
                // tileset's own vpart override (the client mirror map has no
                // vehicle objects, so the native renderer had no cars at all).
                mp_queue_native_vparts();
                mp_queue_native_cursor( snap );
                // DDA MP v4.0a-251: draw the freshly queued overlays now.
                // The snapshot setup already drew the terrain a moment ago,
                // before the overlays existed; without this second draw the
                // cars/highlights stayed invisible until the next frame.
                mp_force_terrain_redraw();
            } else {
                bool have_target = false;
                int rdx = 0;
                int rdy = 0;
                if( mp_throw_active ) {
                    have_target = true;
                    // Aiming: the camera stays on the character, so the
                    // reticle moves across the frame.
                    rdx = mp_throw_dx;
                    rdy = mp_throw_dy;
                } else if( mp_cursor != mp_cursor_mode::none ) {
                    have_target = true;
                    // Looking: the camera sits on the reticle (v4.0a-233), so
                    // the reticle is always at the frame centre.
                    rdx = mp_cursor == mp_cursor_mode::look ? 0 : mp_cursor_dx;
                    rdy = mp_cursor == mp_cursor_mode::look ? 0 : mp_cursor_dy;
                }
                const int tx = snap.width / 2 + rdx;
                const int ty = snap.height / 2 + rdy;
                if( have_target && tx >= 0 && ty >= 0 && tx < snap.width &&
                    ty < snap.height && mp_canvas_tw > 0.0f && mp_canvas_th > 0.0f ) {
                    // The renderer places a cell's top-left at
                    // canvas_center + (cell - size/2) * tile; the cursor sprite
                    // covers that whole cell. Subtracting another half tile put
                    // the brackets on the intersection of four cells.
                    const float px = mp_canvas_cx +
                                     ( tx - snap.width / 2.0f ) * mp_canvas_tw;
                    const float py = mp_canvas_cy +
                                     ( ty - snap.height / 2.0f ) * mp_canvas_th;
                    const float w = mp_canvas_tw;
                    const float h = mp_canvas_th;
                    const float arm = std::max( 5.0f, std::min( w, h ) * 0.25f );
                    const float lw = std::max( 3.0f, std::min( w, h ) * 0.09f );
                    ImDrawList *dl = ImGui::GetForegroundDrawList();
                    const ImU32 col = IM_COL32( 255, 255, 255, 235 );
                    // top-left
                    dl->AddLine( ImVec2( px, py ), ImVec2( px + arm, py ), col, lw );
                    dl->AddLine( ImVec2( px, py ), ImVec2( px, py + arm ), col, lw );
                    // top-right
                    dl->AddLine( ImVec2( px + w - arm, py ), ImVec2( px + w, py ), col, lw );
                    dl->AddLine( ImVec2( px + w, py ), ImVec2( px + w, py + arm ), col, lw );
                    // bottom-left
                    dl->AddLine( ImVec2( px, py + h - arm ), ImVec2( px, py + h ), col, lw );
                    dl->AddLine( ImVec2( px, py + h ), ImVec2( px + arm, py + h ), col, lw );
                    // bottom-right
                    dl->AddLine( ImVec2( px + w - arm, py + h ), ImVec2( px + w, py + h ), col, lw );
                    dl->AddLine( ImVec2( px + w, py + h - arm ), ImVec2( px + w, py + h ), col, lw );
                }
            }
            // DDA MP v4.0a-154: the host's line_trail is a dot on every tile
            // between the character and the target. v4.0a-233: on the native
            // renderer use the host's own call (game::draw_line queues the
            // tileset's line_target sprite along the trajectory); the ImGui
            // dots remain only for the replay backend.
            if( mp_throw_active || mp_cursor == mp_cursor_mode::fire ) {
                map &mp_lh = get_map();
                const int rdx = mp_throw_active ? mp_throw_dx : mp_cursor_dx;
                const int rdy = mp_throw_active ? mp_throw_dy : mp_cursor_dy;
                const tripoint_bub_ms mp_av = get_avatar().pos_bub();
                const tripoint_bub_ms mp_tg = mp_lh.get_bub(
                                                  get_avatar().pos_abs() +
                                                  tripoint_rel_ms( rdx, rdy, 0 ) );
                if( mp_lh.inbounds( mp_tg ) ) {
                    if( mp_native_render_enabled() ) {
                        // DDA MP v4.0a-234: queue the same tileset sprite the
                        // host's aim UI does (line_target endpoint +
                        // animation_line trail). target_line=false, because
                        // cata_tiles::draw_line gates the trail on the viewer's
                        // LOS, which silently dropped it on the client.
                        const std::vector<tripoint_bub_ms> mp_pts = line_to( mp_av, mp_tg );
                        tilecontext->init_draw_line( mp_tg, mp_pts, "line_target", false );
                    }
                    if( mp_canvas_tw > 0.0f && mp_canvas_th > 0.0f ) {
                        const int cx = snap.width / 2;
                        const int cy = snap.height / 2;
                        const int tx = cx + rdx;
                        const int ty = cy + rdy;
                        if( tx >= 0 && ty >= 0 && tx < snap.width && ty < snap.height ) {
                            ImDrawList *dl = ImGui::GetForegroundDrawList();
                            const ImU32 dot = IM_COL32( 255, 255, 255, 200 );
                            const float rad = std::max( 2.0f, std::min( mp_canvas_tw,
                                                                        mp_canvas_th ) * 0.08f );
                            int x = cx;
                            int y = cy;
                            const int dx = std::abs( tx - cx );
                            const int sx = cx < tx ? 1 : -1;
                            const int dy = -std::abs( ty - cy );
                            const int sy = cy < ty ? 1 : -1;
                            int err = dx + dy;
                            while( true ) {
                                if( !( x == cx && y == cy ) && !( x == tx && y == ty ) ) {
                                    // Cell centres: the canvas centre is a cell
                                    // corner, so add half a tile.
                                    const float pcx = mp_canvas_cx +
                                                      ( x - snap.width / 2.0f + 0.5f ) * mp_canvas_tw;
                                    const float pcy = mp_canvas_cy +
                                                      ( y - snap.height / 2.0f + 0.5f ) * mp_canvas_th;
                                    dl->AddCircleFilled( ImVec2( pcx, pcy ), rad, dot );
                                }
                                if( x == tx && y == ty ) {
                                    break;
                                }
                                const int e2 = 2 * err;
                                if( e2 >= dy ) {
                                    err += dy;
                                    x += sx;
                                }
                                if( e2 <= dx ) {
                                    err += dx;
                                    y += sy;
                                }
                            }
                        }
                    }
                }
            }
            if( mp_map_open ) {
                ImDrawList *mdl = ImGui::GetForegroundDrawList();
                const ImGuiIO &mio = ImGui::GetIO();
                const float mfs = ImGui::GetFontSize();
                mdl->AddRectFilled( ImVec2( 0, 0 ), mio.DisplaySize, IM_COL32( 0, 0, 0, 240 ) );
                mdl->AddText( ImVec2( mfs, mfs ), IM_COL32( 235, 235, 235, 255 ),
                              fork_text( "Map" ).c_str() );
                if( mp_mini_map.width > 0 && mp_mini_map.height > 0 &&
                    mp_mini_map.color.size() == static_cast<size_t>( mp_mini_map.width ) *
                    mp_mini_map.height ) {
                    const float avail_w = mio.DisplaySize.x - mfs * 4.0f;
                    const float avail_h = mio.DisplaySize.y - mfs * 6.0f;
                    const float cell = std::max( 2.0f, std::min( avail_w / mp_mini_map.width,
                                                                 avail_h / mp_mini_map.height ) );
                    const float mw = mp_mini_map.width * cell;
                    const float mh = mp_mini_map.height * cell;
                    const float mx = ( mio.DisplaySize.x - mw ) / 2.0f;
                    const float my = ( mio.DisplaySize.y - mh ) / 2.0f;
                    mdl->AddRectFilled( ImVec2( mx - 2, my - 2 ),
                                        ImVec2( mx + mw + 2, my + mh + 2 ),
                                        IM_COL32( 24, 28, 28, 255 ) );
                    for( int yy = 0; yy < mp_mini_map.height; ++yy ) {
                        for( int xx = 0; xx < mp_mini_map.width; ++xx ) {
                            const size_t mi = static_cast<size_t>( yy ) * mp_mini_map.width + xx;
                            if( mi >= mp_mini_map.color.size() ||
                                mi >= mp_mini_map.seen.size() || mp_mini_map.seen[mi] == 0 ) {
                                continue;
                            }
                            const int ci = static_cast<int>( mp_mini_map.color[mi] );
                            const ImU32 col = cataimgui::ImU32_from_color(
                                                  decode_cell_color( ci ) );
                            mdl->AddRectFilled(
                                ImVec2( mx + xx * cell, my + yy * cell ),
                                ImVec2( mx + ( xx + 1 ) * cell, my + ( yy + 1 ) * cell ), col );
                        }
                    }
                    // Avatar at the block centre, then critter beacons.
                    const float cx = mx + mw / 2.0f;
                    const float cy = my + mh / 2.0f;
                    mdl->AddCircle( ImVec2( cx, cy ), std::max( 4.0f, cell * 1.5f ),
                                    IM_COL32( 255, 255, 255, 255 ), 0, 2.0f );
                    for( const minimap_frame::beacon &b : mp_mini_map.beacons ) {
                        const float bx = mx + ( mp_mini_map.width / 2 + b.dx + 0.5f ) * cell;
                        const float by = my + ( mp_mini_map.height / 2 + b.dy + 0.5f ) * cell;
                        const ImU32 bcol = cataimgui::ImU32_from_color(
                                               decode_cell_color( static_cast<int>( b.color ) ) );
                        mdl->AddCircleFilled( ImVec2( bx, by ), std::max( 2.0f, cell * 0.7f ),
                                              bcol );
                    }
                } else {
                    mdl->AddText( ImVec2( mfs, mfs * 3.0f ), IM_COL32( 180, 180, 180, 255 ),
                                  fork_text( "No map data yet." ).c_str() );
                }
                mdl->AddText( ImVec2( mfs, mio.DisplaySize.y - mfs * 2.0f ),
                              IM_COL32( 180, 180, 180, 255 ), fork_text( "[Esc] close" ).c_str() );
            }
            netplay::overlay_end();

            // DDA MP v4.0a-15: context windows above the canvas (overlay pass).
            mp_overlay_inventory( mp_inv_text, mp_inv_open, mp_inv_sel, mp_inv_scroll );

            // Present the freshly drawn frame. The game's own main loop calls
            // refresh_display() every iteration; here input pumping alone is
            // not a reliable present trigger, so the first frame would sit
            // in the buffer until the first keypress without this.
            refresh_display();

#if defined(TILES)
            // DDA MP v4.0a-365 test hook: one client screenshot after the
            // native sidebar has had time to paint, for the visual check.
            if( const char *mp_shot = std::getenv( "DDA_MP_TEST_SCREENSHOT" );
                mp_shot != nullptr && mp_shot[0] != '\0' ) {
                static bool mp_shot_done = false;
                static auto mp_shot_t0 = std::chrono::steady_clock::now();
                if( !mp_shot_done && mp_have_picture &&
                    std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now() - mp_shot_t0 ).count() >= 4 ) {
                    mp_shot_done = true;
                    const bool mp_shot_ok = save_screenshot( mp_shot );
                    // IMG_SavePNG can report a non-zero status after writing a
                    // valid file, so also accept a non-empty output file.
                    bool mp_shot_written = false;
                    if( std::FILE *mp_shot_file = std::fopen( mp_shot, "rb" ) ) {
                        std::fseek( mp_shot_file, 0, SEEK_END );
                        mp_shot_written = std::ftell( mp_shot_file ) > 0;
                        std::fclose( mp_shot_file );
                    }
                    mp_inv_log( std::string( mp_shot_ok || mp_shot_written ?
                                             "test: screenshot " :
                                             "test: screenshot failed " ) + mp_shot );
                }
            }
#endif

            // DDA MP v3.9 probe: first iterations with ticks/snap facts, so a
            // "menu until first input" phase can be pinned to a present-gate
            // rejection (see the "present #N [client]" lines around it).
            {
                static int mp_view_probe = 0;
                if( mp_view_probe < 200 ) {
                    ++mp_view_probe;
                    mp_tlog( string_format(
                                 "view it=%d t=%u recv=%zu canvas=%d ph=%d",
                                 mp_view_probe, GetTicks(),
                                 snap.cells.size(), mp_canvas_ok ? 1 : 0,
                                 mp_have_picture ? 0 : 1 ) );
                }
            }

            // DDA MP test hook: open the look cursor after the first picture so
            // an automated run can verify the reticle/info panel rendering.
            if( const char *test_look = std::getenv( "DDA_MP_TEST_CLIENT_LOOK" );
                test_look != nullptr && test_look[0] != '\0' ) {
                static bool mp_test_look_once = false;
                if( !mp_test_look_once && mp_have_picture ) {
                    mp_test_look_once = true;
                    mp_cursor = mp_cursor_mode::look;
                    mp_cursor_dx = 8;
                    mp_cursor_dy = 0;
                    mp_inv_log( "test: look cursor" );
                    mp_tlog( string_format(
                                 "look geom cx=%.1f cy=%.1f tw=%.1f th=%.1f term=%dx%d font=%dx%d",
                                 mp_canvas_cx, mp_canvas_cy, mp_canvas_tw, mp_canvas_th,
                                 TERMX, TERMY, font_px_w, font_px_h ) );
                }
                // Prefer an NPC/monster tile so the creature section of the
                // look panel (character block, worn gear, attitude background)
                // is exercised too. Keep scanning: the first picture often
                // arrives before any creature is streamed.
                static bool mp_test_look_on_creature = false;
                if( mp_cursor == mp_cursor_mode::look && !mp_test_look_on_creature ) {
                    for( const snapshot::creature_frame &cf : snap.creatures ) {
                        if( cf.az != snap.origin_z ) {
                            continue;
                        }
                        const int ddx = cf.ax - snap.origin_x;
                        const int ddy = cf.ay - snap.origin_y;
                        if( std::abs( ddx ) < snap.width / 2 &&
                            std::abs( ddy ) < snap.height / 2 ) {
                            mp_cursor_dx = ddx;
                            mp_cursor_dy = ddy;
                            mp_test_look_on_creature = true;
                            mp_inv_log( string_format( "test: look creature offset %d,%d",
                                                       ddx, ddy ) );
                            break;
                        }
                    }
                }
            }
            // DDA MP test hook: open the stock look-around screen after the
            // first picture. DDA_MP_TEST_LOOK_AUTO pushes Escape from an SDL
            // timer so the blocking UI closes in automated runs;
            // DDA_MP_TEST_LOOK_SHOT captures the panel from its draw callback.
            if( const char *test_native_look =
                    std::getenv( "DDA_MP_TEST_CLIENT_LOOK_NATIVE" );
                test_native_look != nullptr && test_native_look[0] != '\0' ) {
                static bool mp_test_native_look_once = false;
                if( !mp_test_native_look_once && mp_have_picture ) {
                    mp_test_native_look_once = true;
                    mp_inv_log( "test: native look begin" );
                    mp_run_client_look_around();
                    mp_inv_log( "test: native look done" );
                }
            }
            // DDA MP test hook: open the stock construction screen after the
            // first picture. DDA_MP_TEST_CONSTRUCT_AUTO pushes Escape from an
            // SDL timer; DDA_MP_TEST_CONSTRUCT_SHOT captures the menu;
            // DDA_MP_TEST_CONSTRUCT_GROUP skips the list and picks a group
            // through the native preview/direction path.
            if( const char *test_native_construct =
                    std::getenv( "DDA_MP_TEST_CLIENT_CONSTRUCT_NATIVE" );
                test_native_construct != nullptr && test_native_construct[0] != '\0' ) {
                static bool mp_test_native_construct_once = false;
                if( !mp_test_native_construct_once && mp_have_picture ) {
                    mp_test_native_construct_once = true;
                    mp_inv_log( "test: native construction begin" );
                    mp_run_client_construct();
                    mp_inv_log( "test: native construction done" );
                }
            }
            // DDA MP test hook: report NPC frames once the first snapshots are
            // in, so an automated run can tell whether the test world has one.
            if( const char *test_npcs = std::getenv( "DDA_MP_TEST_LOG_NPCS" );
                test_npcs != nullptr && test_npcs[0] != '\0' ) {
                static bool mp_test_npcs_done = false;
                static int mp_test_npc_frames = 0;
                if( !mp_test_npcs_done && ++mp_test_npc_frames >= 10 ) {
                    mp_test_npcs_done = true;
                    const tripoint_abs_ms avpos = get_avatar().pos_abs();
                    int found = 0;
                    for( const snapshot::creature_frame &cf : snap.creatures ) {
                        if( cf.kind != 1 ) {
                            continue;
                        }
                        ++found;
                        mp_inv_log( string_format(
                                        "test: npc dx=%d dy=%d json=%.160s",
                                        cf.ax - avpos.x(), cf.ay - avpos.y(), cf.json.c_str() ) );
                    }
                    if( found == 0 ) {
                        mp_inv_log( "test: npc none" );
                    }
                }
            }
            // DDA MP test hook: put the client into long wait/AFK so the host
            // can advance rounds without it.
            if( const char *test_afk = std::getenv( "DDA_MP_TEST_CLIENT_AFK" );
                test_afk != nullptr && test_afk[0] != '\0' ) {
                static bool mp_test_afk_once = false;
                if( !mp_test_afk_once ) {
                    mp_test_afk_once = true;
                    netplay::client_send_afk( true );
                    mp_inv_log( "test: client afk" );
                }
            }
            // DDA MP v4.0a-290 test hook: send one generic command through
            // the intent registry after the first picture.
            if( const char *test_intent = std::getenv( "DDA_MP_TEST_CLIENT_INTENT" );
                test_intent != nullptr && test_intent[0] != '\0' ) {
                static bool mp_test_intent_once = false;
                if( !mp_test_intent_once && mp_have_picture && mp_native_avatar_ready ) {
                    mp_test_intent_once = true;
                    netplay::client_send_intent( test_intent, 0, {} );
                    mp_inv_log( std::string( "test: intent " ) + test_intent );
                }
            }
            // DDA MP v4.0a-303 test hook: spawn a test car (host env), wait
            // for the mirror vehicle, then open the native vehicle screen.
            if( const char *test_veh = std::getenv( "DDA_MP_TEST_CLIENT_VEH_INTERACT" );
                test_veh != nullptr && test_veh[0] != '\0' ) {
                static bool mp_test_veh_asked = false;
                static bool mp_test_veh_opened = false;
                static int mp_test_veh_view_frames = 0;
                if( !mp_test_veh_opened ) {
                    // Wait until the netplay map canvas is actually up; opening
                    // the native vehicle UI while the client still shows the
                    // title screen leaves the window black.
                    const bool mp_veh_view_ready =
                        mp_have_picture && static_cast<bool>( g->w_terrain );
                    if( mp_veh_view_ready ) {
                        ++mp_test_veh_view_frames;
                    }
                    if( mp_veh_view_ready && mp_test_veh_view_frames > 20 &&
                        get_map().veh_at( get_avatar().pos_bub() ) ) {
                        mp_test_veh_opened = true;
                        mp_inv_log( "test: native veh_interact open" );
                        mp_client_dispatch_action( ACTION_EXAMINE, "", "" );
                    } else if( !mp_test_veh_asked && mp_native_avatar_ready &&
                               mp_veh_view_ready ) {
                        mp_test_veh_asked = true;
                        netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                        mp_inv_log( "test: native veh_interact spawn car" );
                    }
                }
            }
            // DDA MP test hook: send one engine action from the client after
            // the first picture, so automated runs can exercise the host's
            // per-action message routing (smash emits action messages).
            if( const char *test_action = std::getenv( "DDA_MP_TEST_CLIENT_ACTION" );
                test_action != nullptr && test_action[0] != '\0' ) {
                static bool mp_test_action_once = false;
                const std::string test_action_name( test_action );
                const bool test_needs_wield =
                    test_action_name == "use_wielded" || test_action_name == "mend";
                bool test_action_ready = true;
                if( test_action_name == "autoattack" ) {
                    // Wait until the host's spawned test monster is streamed,
                    // otherwise the action can run before the spawn.
                    test_action_ready = false;
                    const tripoint_abs_ms avpos = get_avatar().pos_abs();
                    for( const snapshot::creature_frame &cf : snap.creatures ) {
                        if( cf.kind == 0 && cf.ax - avpos.x() == 1 &&
                            cf.ay - avpos.y() == 0 ) {
                            test_action_ready = true;
                            break;
                        }
                    }
                }
                if( !mp_test_action_once && mp_native_avatar_ready && test_action_ready &&
                    ( !test_needs_wield || get_avatar().get_wielded_item() ) ) {
                    const std::string action_name( test_action );
                    bool sent = true;
                    const auto mp_test_find_npc = [&]( int &dx, int &dy ) -> bool {
                        const tripoint_abs_ms avpos = get_avatar().pos_abs();
                        for( const snapshot::creature_frame &cf : snap.creatures ) {
                            if( cf.kind == 1 ) {
                                dx = cf.ax - avpos.x();
                                dy = cf.ay - avpos.y();
                                return true;
                            }
                        }
                        return false;
                    };
                    if( action_name == "smash" || action_name == "smash_native" ) {
                        // DDA MP v4.0a-386: exercise the native choose_adjacent
                        // prompt. The harness sets DDA_MP_TEST_SMASH_DIR to the
                        // direction the SDL timer presses.
                        mp_run_native_smash();
                        mp_inv_log( "test: smash native" );
                    } else if( action_name == "smash_corpse" ) {
                        // DDA MP test hook: target the revivable corpse the
                        // host's DDA_MP_TEST_HOST_CORPSE hook placed at +1,0.
                        netplay::client_send_intent( "smash", 0, { 1, 0 } );
                        mp_inv_log( "test: smash corpse 1,0" );
                    } else if( action_name == "smash_corpse_spam" ) {
                        // DDA MP bug repro: repeat the smash order like a held
                        // key, to check whether every duplicate starts another
                        // pulp activity / session picture on the host.
                        static auto mp_sc_t0 = std::chrono::steady_clock::now();
                        const long long mp_sc_ms =
                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - mp_sc_t0 ).count();
                        if( mp_sc_ms < 15000 ) {
                            netplay::client_send_intent( "smash", 0, { 1, 0 } );
                            sent = false;
                        } else {
                            netplay::client_send_intent( "smash", 0, { 1, 0 } );
                            mp_inv_log( "test: smash corpse spam done" );
                        }
                    } else if( action_name == "cycle_move" ) {
                        netplay::client_send_client_action( ACTION_CYCLE_MOVE );
                    } else if( action_name == "turn_gate" ) {
                        // DDA MP v4.0a-378: WAIT finishes the order (pool 0);
                        // the following step must be refused, so the masked
                        // avatar stays on its tile instead of walking again.
                        // The host keeps one key slot per session, so WAIT and
                        // UP are sent in separate ticks; the round stays open
                        // via DDA_MP_TEST_HOLD_ROUND on the host.
                        static int mp_tg_phase = 0;
                        static auto mp_tg_t0 = std::chrono::steady_clock::now();
                        static tripoint_abs_ms mp_tg_from;
                        const long long mp_tg_ms =
                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - mp_tg_t0 ).count();
                        if( mp_tg_phase == 0 ) {
                            mp_tg_t0 = std::chrono::steady_clock::now();
                            mp_tg_from = get_avatar().pos_abs();
                            key_event mp_tg_wait;
                            mp_tg_wait.code = 20; // WAIT
                            client_send_keys( { mp_tg_wait } );
                            mp_inv_log( "test: turn gate wait sent" );
                            ++mp_tg_phase;
                            sent = false;
                        } else if( mp_tg_phase == 1 && mp_tg_ms > 1500 ) {
                            key_event mp_tg_up;
                            mp_tg_up.code = 3;    // UP
                            client_send_keys( { mp_tg_up } );
                            mp_inv_log( "test: turn gate step sent" );
                            ++mp_tg_phase;
                            sent = false;
                        } else if( mp_tg_phase == 2 && mp_tg_ms > 5000 ) {
                            const tripoint_abs_ms now = get_avatar().pos_abs();
                            const bool stayed = now == mp_tg_from;
                            mp_inv_log( string_format(
                                            "test turn gate from=%d,%d to=%d,%d stayed=%d ok=%d",
                                            mp_tg_from.x(), mp_tg_from.y(),
                                            now.x(), now.y(), stayed ? 1 : 0,
                                            stayed ? 1 : 0 ) );
                            ++mp_tg_phase;
                            sent = true;
                        } else {
                            sent = false;
                        }
                    } else if( action_name == "bodygraph" ) {
                        mp_client_dispatch_action( ACTION_BODYSTATUS, "", "" );
                    } else if( action_name == "medical" ) {
                        mp_client_dispatch_action( ACTION_MEDICAL, "", "" );
                    } else if( action_name == "factions" ) {
                        mp_client_dispatch_action( ACTION_FACTIONS, "", "" );
                    } else if( action_name == "sky" ) {
                        mp_client_dispatch_action( ACTION_SKY, "", "" );
                    } else if( action_name == "map" ) {
                        mp_client_dispatch_action( ACTION_MAP, "", "" );
                    } else if( action_name == "style" ) {
                        mp_client_dispatch_action( ACTION_PICK_STYLE, "", "" );
                    } else if( action_name == "npc" ) {
                        mp_run_npc_interact( "Test NPC", 1, 0 );
                    } else if( action_name == "dialogue" ) {
                        mp_run_dialogue(
                            "Test NPC: Hello." "\x1f" "0" "\x1e" "Option A" "\x1f"
                            "1" "\x1e" "Option B" "\x1f" "-1" "\x1e" "Close" );
                    } else if( action_name == "npc_talk" ) {
                        netplay::client_send_intent( "talk_npc", 0, { 0, -1 } );
                    } else if( action_name == "npc_real_talk" ||
                               action_name == "npc_real_missions" ||
                               action_name == "npc_real_trade" ||
                               action_name == "npc_real_sell" ) {
                        int dx = 0;
                        int dy = 0;
                        if( mp_test_find_npc( dx, dy ) ) {
                            if( action_name == "npc_real_talk" ) {
                                netplay::client_send_intent( "talk_npc", 0, { dx, dy } );
                            } else if( action_name == "npc_real_missions" ) {
                                mp_mission_dx = dx;
                                mp_mission_dy = dy;
                                // Timestamp for the optional auto turn-in step.
                                mp_test_mission_accepted = std::chrono::steady_clock::now();
                                netplay::client_send_intent( "mission_offers", 0, { dx, dy } );
                            } else if( action_name == "npc_real_sell" ) {
                                mp_trade_dx = dx;
                                mp_trade_dy = dy;
                                netplay::client_send_intent( "trade_list", 0, { dx, dy, 1 } );
                            } else {
                                mp_trade_dx = dx;
                                mp_trade_dy = dy;
                                netplay::client_send_intent( "trade_list", 0, { dx, dy, 0 } );
                            }
                            mp_inv_log( string_format( "test: npc target %d,%d", dx, dy ) );
                        } else {
                            sent = false;
                        }
                    } else if( action_name == "npc_real_turnin" ) {
                        int dx = 0;
                        int dy = 0;
                        if( mp_test_find_npc( dx, dy ) ) {
                            mp_mission_dx = dx;
                            mp_mission_dy = dy;
                            netplay::client_send_intent( "mission_turnin_list", 0,
                                                         { dx, dy } );
                            mp_inv_log( string_format( "test: turnin list %d,%d", dx, dy ) );
                        } else {
                            sent = false;
                        }
                    } else if( action_name == "missions" ) {
                        mp_run_mission_journal(
                            "Test mission" "\x1e" "In progress" "\x1e" "Do the thing" "\x1f"
                            "Second mission" "\x1e" "Completed" "\x1e" "Already done" );
                    } else if( action_name == "diary" ) {
                        mp_client_dispatch_action( ACTION_DIARY, "", "" );
                    } else if( action_name == "spells" ) {
                        mp_client_dispatch_action( ACTION_CAST_SPELL, "", "" );
                    } else if( action_name == "spell_cast" ) {
                        netplay::client_send_intent( "test_spell_cast", 0, {} );
                    } else if( action_name == "use_wielded" ) {
                        mp_client_dispatch_action( ACTION_USE_WIELDED, "", "" );
                    } else if( action_name == "mend" ) {
                        mp_client_dispatch_action( ACTION_MEND, "", "" );
                    } else if( action_name == "autoattack" ) {
                        netplay::client_send_intent( "autoattack", 0, {} );
                    } else if( action_name == "audit" ) {
                        // DDA MP v4.0a-309: exercise the new validators:
                        // out-of-range fire, far NPC, pickup by stable uid.
                        netplay::client_send_intent( "fire", 0, { 50, 0, 1 } );
                        netplay::client_send_intent( "talk_npc", 0, { 10, 10 } );
                        netplay::client_send_client_action( ACTION_PICKUP );
                        mp_inv_log( "test: audit validators" );
                    } else if( action_name == "int_prompt" ) {
                        netplay::client_send_intent( "test_int_prompt", 0, {} );
                        mp_inv_log( "test: int prompt" );
                    } else if( action_name == "prompt_chain" ) {
                        static bool mp_pc_sent = false;
                        static auto mp_pc_t0 = std::chrono::steady_clock::now();
                        if( !mp_pc_sent ) {
                            if( std::chrono::steady_clock::now() - mp_pc_t0 <
                                std::chrono::seconds( 3 ) ) {
                                sent = false;
                            } else {
                                mp_pc_sent = true;
                                netplay::client_send_intent( "test_prompt_chain", 0, {} );
                                mp_inv_log( "test: prompt chain" );
                            }
                        }
                    } else if( action_name == "direction_prompt" ) {
                        static bool mp_dp_sent = false;
                        static auto mp_dp_t0 = std::chrono::steady_clock::now();
                        if( !mp_dp_sent ) {
                            if( std::chrono::steady_clock::now() - mp_dp_t0 <
                                std::chrono::seconds( 3 ) ) {
                                sent = false;
                            } else {
                                mp_dp_sent = true;
                                netplay::client_send_intent( "test_direction_prompt", 0, {} );
                                mp_inv_log( "test: direction prompt" );
                            }
                        }
                    } else if( action_name == "hotwire" ) {
                        static int mp_hot_phase = 0;
                        static auto mp_hot_t0 = std::chrono::steady_clock::now();
                        if( mp_hot_phase == 0 ) {
                            mp_hot_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: hotwire spawn car" );
                            ++mp_hot_phase;
                            sent = false;
                        } else {
                            const long long mp_hot_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_hot_t0 ).count();
                            if( mp_hot_phase == 1 && mp_hot_ms > 2500 ) {
                                netplay::client_send_client_action( ACTION_CONTROL_VEHICLE );
                                mp_inv_log( "test: hotwire control 1" );
                                ++mp_hot_phase;
                                sent = false;
                            } else if( mp_hot_phase == 2 && mp_hot_ms > 6000 ) {
                                netplay::client_send_client_action( ACTION_CONTROL_VEHICLE );
                                mp_inv_log( "test: hotwire control 2" );
                                ++mp_hot_phase;
                                sent = false;
                            } else if( mp_hot_phase == 3 && mp_hot_ms > 8000 ) {
                                mp_inv_log( "test: hotwire done" );
                                ++mp_hot_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "autopilot" ) {
                        static int mp_ap_phase = 0;
                        static auto mp_ap_t0 = std::chrono::steady_clock::now();
                        if( mp_ap_phase == 0 ) {
                            mp_ap_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: autopilot spawn car" );
                            ++mp_ap_phase;
                            sent = false;
                        } else {
                            const long long mp_ap_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_ap_t0 ).count();
                            if( mp_ap_phase == 1 && mp_ap_ms > 2500 ) {
                                netplay::client_send_intent( "vehicle_autopilot", 0, { 0 } );
                                mp_inv_log( "test: autopilot follow" );
                                ++mp_ap_phase;
                                sent = false;
                            } else if( mp_ap_phase == 2 && mp_ap_ms > 5000 ) {
                                netplay::client_send_intent( "vehicle_autopilot", 0, { 2 } );
                                mp_inv_log( "test: autopilot cas" );
                                ++mp_ap_phase;
                                sent = false;
                            } else if( mp_ap_phase == 3 && mp_ap_ms > 7000 ) {
                                netplay::client_send_intent( "vehicle_autopilot", 0, { 1 } );
                                mp_inv_log( "test: autopilot stop" );
                                ++mp_ap_phase;
                                sent = false;
                            } else if( mp_ap_phase == 4 && mp_ap_ms > 9000 ) {
                                netplay::client_send_intent( "vehicle_autopilot", 0, { 3 } );
                                mp_inv_log( "test: autopilot patrol" );
                                ++mp_ap_phase;
                                sent = false;
                            } else if( mp_ap_phase == 5 && mp_ap_ms > 11000 ) {
                                mp_inv_log( "test: autopilot done" );
                                ++mp_ap_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "autopilot_follow" ) {
                        // DDA MP v4.0a-362: verify the follow target belongs
                        // to the session avatar before and after stopping.
                        static int mp_af_phase = 0;
                        static auto mp_af_t0 = std::chrono::steady_clock::now();
                        if( mp_af_phase == 0 ) {
                            mp_af_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: autopilot follow spawn" );
                            ++mp_af_phase;
                            sent = false;
                        } else {
                            const long long mp_af_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_af_t0 ).count();
                            if( mp_af_phase == 1 && mp_af_ms > 2500 ) {
                                netplay::client_send_intent( "vehicle_autopilot", 0, { 0 } );
                                mp_inv_log( "test: autopilot follow on" );
                                ++mp_af_phase;
                                sent = false;
                            } else if( mp_af_phase == 2 && mp_af_ms > 5000 ) {
                                netplay::client_send_intent(
                                    "test_autopilot_verify", 0, { 1 } );
                                mp_inv_log( "test: autopilot follow verify" );
                                ++mp_af_phase;
                                sent = false;
                            } else if( mp_af_phase == 3 && mp_af_ms > 7500 ) {
                                netplay::client_send_intent( "vehicle_autopilot", 0, { 1 } );
                                mp_inv_log( "test: autopilot follow stop" );
                                ++mp_af_phase;
                                sent = false;
                            } else if( mp_af_phase == 4 && mp_af_ms > 9500 ) {
                                netplay::client_send_intent(
                                    "test_autopilot_verify", 0, { 0 } );
                                mp_inv_log( "test: autopilot stop verify" );
                                ++mp_af_phase;
                                sent = false;
                            } else if( mp_af_phase == 5 && mp_af_ms > 11500 ) {
                                mp_inv_log( "test: autopilot follow done" );
                                ++mp_af_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "vehicle_drag" ) {
                        static int mp_vd_phase = 0;
                        static auto mp_vd_t0 = std::chrono::steady_clock::now();
                        if( mp_vd_phase == 0 ) {
                            mp_vd_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: vehicle drag spawn" );
                            ++mp_vd_phase;
                            sent = false;
                        } else {
                            const long long mp_vd_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_vd_t0 ).count();
                            if( mp_vd_phase == 1 && mp_vd_ms > 3000 ) {
                                key_event mp_vd_ke;
                                mp_vd_ke.code = 3; // north, pulling the grabbed car
                                client_send_keys( { mp_vd_ke } );
                                mp_inv_log( "test: vehicle drag step" );
                                ++mp_vd_phase;
                                sent = false;
                            } else if( mp_vd_phase == 2 && mp_vd_ms > 6500 ) {
                                mp_inv_log( "test: vehicle drag done" );
                                ++mp_vd_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "stale_anchor" ) {
                        static bool mp_sa_sent = false;
                        static auto mp_sa_t0 = std::chrono::steady_clock::now();
                        if( !mp_sa_sent ) {
                            if( std::chrono::steady_clock::now() - mp_sa_t0 <
                                std::chrono::seconds( 3 ) ) {
                                sent = false;
                            } else {
                                mp_sa_sent = true;
                                const tripoint_abs_ms p = get_avatar().pos_abs();
                                netplay::client_send_intent_stale_anchor(
                                    "examine_at", 0, { 1, 0 }, "",
                                    p.x() + 5, p.y() + 5, p.z() );
                                mp_inv_log( "test: stale anchor sent" );
                                sent = true;
                            }
                        } else {
                            sent = true;
                        }
                    } else if( action_name == "idle" ) {
                        static const auto mp_idle_t0 = std::chrono::steady_clock::now();
                        static auto mp_idle_last_wait =
                            std::chrono::steady_clock::now() - std::chrono::seconds( 10 );
                        const char *idle_env = std::getenv( "DDA_MP_TEST_IDLE_SEC" );
                        const int idle_sec = idle_env != nullptr ?
                                             std::max( 1, std::atoi( idle_env ) ) : 45;
                        if( std::getenv( "DDA_MP_TEST_IDLE_WAIT" ) != nullptr &&
                            std::chrono::steady_clock::now() - mp_idle_last_wait >
                            std::chrono::seconds( 2 ) ) {
                            mp_idle_last_wait = std::chrono::steady_clock::now();
                            netplay::client_send_client_action( ACTION_WAIT );
                        }
                        if( std::chrono::steady_clock::now() - mp_idle_t0 >
                            std::chrono::seconds( idle_sec ) ) {
                            mp_inv_log( "test: idle done" );
                            sent = true;
                        } else {
                            sent = false;
                        }
                    } else if( action_name == "swim" || action_name == "mount_swim" ||
                               action_name == "phase" ) {
                        static int mp_sw_phase = 0;
                        static auto mp_sw_t0 = std::chrono::steady_clock::now();
                        if( mp_sw_phase == 0 ) {
                            mp_sw_t0 = std::chrono::steady_clock::now();
                            mp_sw_phase = 1;
                            sent = false;
                        } else {
                            const long long mp_sw_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_sw_t0 ).count();
                            if( mp_sw_phase == 1 && mp_sw_ms > 3000 ) {
                                key_event mp_sw_ke;
                                mp_sw_ke.code = 2;
                                client_send_keys( { mp_sw_ke } );
                                mp_inv_log( action_name == "phase" ?
                                            "test: phase step" : "test: swim step" );
                                ++mp_sw_phase;
                                sent = false;
                            } else if( mp_sw_phase == 2 && mp_sw_ms > 5500 ) {
                                mp_inv_log( action_name == "phase" ?
                                            "test: phase done" : "test: swim done" );
                                ++mp_sw_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "stairs" || action_name == "ramp" ||
                               action_name == "mount_stairs" ) {
                        static int mp_st_phase = 0;
                        static auto mp_st_t0 = std::chrono::steady_clock::now();
                        if( mp_st_phase == 0 ) {
                            mp_st_t0 = std::chrono::steady_clock::now();
                            mp_st_phase = 1;
                            sent = false;
                        } else {
                            const long long mp_st_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_st_t0 ).count();
                            if( mp_st_phase == 1 && mp_st_ms > 3000 ) {
                                netplay::client_send_client_action( ACTION_MOVE_UP );
                                mp_inv_log( "test: stairs up" );
                                ++mp_st_phase;
                                sent = false;
                            } else if( mp_st_phase == 2 && mp_st_ms > 5500 ) {
                                mp_inv_log( "test: stairs done" );
                                ++mp_st_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "cargo_pickup" ) {
                        static int mp_cp_phase = 0;
                        static auto mp_cp_t0 = std::chrono::steady_clock::now();
                        static const auto mp_cp_start = std::chrono::steady_clock::now();
                        if( mp_cp_phase == 0 ) {
                            if( std::chrono::steady_clock::now() - mp_cp_start <
                                std::chrono::seconds( 4 ) ) {
                                sent = false;
                            } else {
                                mp_cp_t0 = std::chrono::steady_clock::now();
                                netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                                mp_inv_log( "test: cargo spawn" );
                                ++mp_cp_phase;
                                sent = false;
                            }
                        } else {
                            const long long mp_cp_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_cp_t0 ).count();
                            if( mp_cp_phase == 1 && mp_cp_ms > 2500 ) {
                                netplay::client_send_intent(
                                    "test_cargo_pickup_list", 0, {} );
                                mp_inv_log( "test: cargo list" );
                                ++mp_cp_phase;
                                sent = false;
                            } else if( mp_cp_phase == 2 && mp_cp_ms > 4500 ) {
                                netplay::client_send_intent(
                                    "test_cargo_pickup_verify", 0, {} );
                                mp_inv_log( "test: cargo verify" );
                                ++mp_cp_phase;
                                sent = false;
                            } else if( mp_cp_phase == 3 && mp_cp_ms > 6500 ) {
                                mp_inv_log( "test: cargo done" );
                                ++mp_cp_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "travel_drive" ) {
                        static int mp_td_phase = 0;
                        static auto mp_td_t0 = std::chrono::steady_clock::now();
                        static const auto mp_td_start = std::chrono::steady_clock::now();
                        if( mp_td_phase == 0 ) {
                            if( std::chrono::steady_clock::now() - mp_td_start <
                                std::chrono::seconds( 4 ) ) {
                                sent = false;
                            } else {
                                mp_td_t0 = std::chrono::steady_clock::now();
                                netplay::client_send_intent(
                                    "test_travel_drive_setup", 0, {} );
                                mp_inv_log( "test: travel drive setup" );
                                ++mp_td_phase;
                                sent = false;
                            }
                        } else {
                            const long long mp_td_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_td_t0 ).count();
                            if( mp_td_phase == 1 && mp_td_ms > 4500 ) {
                                netplay::client_send_intent(
                                    "test_travel_drive_verify", 0, {} );
                                mp_inv_log( "test: travel drive verify" );
                                ++mp_td_phase;
                                sent = false;
                            } else if( mp_td_phase == 2 && mp_td_ms > 7000 ) {
                                mp_inv_log( "test: travel drive done" );
                                ++mp_td_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "faucet_test" ) {
                        static int mp_faucet_phase = 0;
                        static auto mp_faucet_t0 = std::chrono::steady_clock::now();
                        if( mp_faucet_phase == 0 ) {
                            mp_faucet_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: faucet spawn car" );
                            ++mp_faucet_phase;
                            sent = false;
                        } else {
                            const long long mp_faucet_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_faucet_t0 ).count();
                            if( mp_faucet_phase == 1 && mp_faucet_ms > 2500 ) {
                                netplay::client_send_client_action( ACTION_CONTROL_VEHICLE );
                                mp_inv_log( "test: faucet control" );
                                ++mp_faucet_phase;
                                sent = false;
                            } else if( mp_faucet_phase == 2 && mp_faucet_ms > 5000 ) {
                                netplay::client_send_intent( "vehicle_menu", 0, {} );
                                mp_inv_log( "test: faucet menu request" );
                                ++mp_faucet_phase;
                                sent = false;
                            } else if( mp_faucet_phase == 3 && mp_faucet_ms > 8500 ) {
                                mp_inv_log( "test: faucet done" );
                                ++mp_faucet_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "workbench_test" ) {
                        static int mp_wb_phase = 0;
                        static auto mp_wb_t0 = std::chrono::steady_clock::now();
                        if( mp_wb_phase == 0 ) {
                            mp_wb_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: workbench spawn" );
                            ++mp_wb_phase;
                            sent = false;
                        } else {
                            const long long mp_wb_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_wb_t0 ).count();
                            if( mp_wb_phase == 1 && mp_wb_ms > 2500 ) {
                                mp_client_dispatch_action( ACTION_EXAMINE, "", "" );
                                mp_inv_log( "test: workbench examine" );
                                ++mp_wb_phase;
                                sent = false;
                            } else if( mp_wb_phase == 2 && mp_wb_ms > 6000 ) {
                                mp_inv_log( "test: workbench done" );
                                ++mp_wb_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "vehicle_tool_test" ) {
                        static int mp_tool_phase = 0;
                        static auto mp_tool_t0 = std::chrono::steady_clock::now();
                        if( mp_tool_phase == 0 ) {
                            mp_tool_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: vehicle tool spawn" );
                            ++mp_tool_phase;
                            sent = false;
                        } else {
                            const long long mp_tool_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_tool_t0 ).count();
                            if( mp_tool_phase == 1 && mp_tool_ms > 2500 ) {
                                mp_client_dispatch_action( ACTION_EXAMINE, "", "" );
                                mp_inv_log( "test: vehicle tool examine" );
                                ++mp_tool_phase;
                                sent = false;
                            } else if( mp_tool_phase == 2 && mp_tool_ms > 8000 ) {
                                mp_inv_log( "test: vehicle tool done" );
                                ++mp_tool_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "smart_engine_test" ) {
                        static int mp_se_phase = 0;
                        static auto mp_se_t0 = std::chrono::steady_clock::now();
                        if( mp_se_phase == 0 ) {
                            mp_se_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: smart engine spawn" );
                            ++mp_se_phase;
                            sent = false;
                        } else {
                            const long long mp_se_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_se_t0 ).count();
                            if( mp_se_phase == 1 && mp_se_ms > 2500 ) {
                                netplay::client_send_client_action( ACTION_CONTROL_VEHICLE );
                                mp_inv_log( "test: smart engine control" );
                                ++mp_se_phase;
                                sent = false;
                            } else if( mp_se_phase == 2 && mp_se_ms > 5000 ) {
                                netplay::client_send_intent( "vehicle_menu", 0, {} );
                                mp_inv_log( "test: smart engine menu request" );
                                ++mp_se_phase;
                                sent = false;
                            } else if( mp_se_phase == 3 && mp_se_ms > 9000 ) {
                                mp_inv_log( "test: smart engine done" );
                                ++mp_se_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "turret_reload_test" ) {
                        static int mp_tr_phase = 0;
                        static auto mp_tr_t0 = std::chrono::steady_clock::now();
                        if( mp_tr_phase == 0 ) {
                            mp_tr_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: turret reload spawn" );
                            ++mp_tr_phase;
                            sent = false;
                        } else {
                            const long long mp_tr_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_tr_t0 ).count();
                            if( mp_tr_phase == 1 && mp_tr_ms > 2500 ) {
                                netplay::client_send_client_action( ACTION_CONTROL_VEHICLE );
                                mp_inv_log( "test: turret reload control" );
                                ++mp_tr_phase;
                                sent = false;
                            } else if( mp_tr_phase == 2 && mp_tr_ms > 5000 ) {
                                netplay::client_send_intent( "vehicle_menu", 0, {} );
                                mp_inv_log( "test: turret reload menu request" );
                                ++mp_tr_phase;
                                sent = false;
                            } else if( mp_tr_phase == 3 && mp_tr_ms > 9000 ) {
                                mp_inv_log( "test: turret reload done" );
                                ++mp_tr_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "turret_aim_test" ) {
                        static int mp_ta_phase = 0;
                        static auto mp_ta_t0 = std::chrono::steady_clock::now();
                        if( mp_ta_phase == 0 ) {
                            mp_ta_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: turret aim spawn" );
                            ++mp_ta_phase;
                            sent = false;
                        } else {
                            const long long mp_ta_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_ta_t0 ).count();
                            if( mp_ta_phase == 1 && mp_ta_ms > 2500 ) {
                                netplay::client_send_client_action( ACTION_CONTROL_VEHICLE );
                                mp_inv_log( "test: turret aim control" );
                                ++mp_ta_phase;
                                sent = false;
                            } else if( mp_ta_phase == 2 && mp_ta_ms > 5000 ) {
                                netplay::client_send_intent( "vehicle_menu", 0, {} );
                                mp_inv_log( "test: turret aim menu request" );
                                ++mp_ta_phase;
                                sent = false;
                            } else if( mp_ta_phase == 3 && mp_ta_ms > 9000 ) {
                                mp_inv_log( "test: turret aim done" );
                                ++mp_ta_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "eoc_test" ) {
                        static int mp_eoc_phase = 0;
                        static auto mp_eoc_t0 = std::chrono::steady_clock::now();
                        if( mp_eoc_phase == 0 ) {
                            mp_eoc_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: eoc spawn" );
                            ++mp_eoc_phase;
                            sent = false;
                        } else {
                            const long long mp_eoc_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_eoc_t0 ).count();
                            if( mp_eoc_phase == 1 && mp_eoc_ms > 2500 ) {
                                netplay::client_send_client_action( ACTION_CONTROL_VEHICLE );
                                mp_inv_log( "test: eoc control" );
                                ++mp_eoc_phase;
                                sent = false;
                            } else if( mp_eoc_phase == 2 && mp_eoc_ms > 5000 ) {
                                netplay::client_send_intent( "vehicle_menu", 0, {} );
                                mp_inv_log( "test: eoc menu request" );
                                ++mp_eoc_phase;
                                sent = false;
                            } else if( mp_eoc_phase == 3 && mp_eoc_ms > 9000 ) {
                                mp_inv_log( "test: eoc done" );
                                ++mp_eoc_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "utility_test" ) {
                        static int mp_ut_phase = 0;
                        static auto mp_ut_t0 = std::chrono::steady_clock::now();
                        if( mp_ut_phase == 0 ) {
                            mp_ut_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: utility spawn" );
                            ++mp_ut_phase;
                            sent = false;
                        } else {
                            const long long mp_ut_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_ut_t0 ).count();
                            if( mp_ut_phase == 1 && mp_ut_ms > 2500 ) {
                                netplay::client_send_intent( "test_vehicle_utility", 0, {} );
                                mp_inv_log( "test: utility use" );
                                ++mp_ut_phase;
                                sent = false;
                            } else if( mp_ut_phase == 2 && mp_ut_ms > 6000 ) {
                                mp_inv_log( "test: utility done" );
                                ++mp_ut_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "tiedown_test" ) {
                        static int mp_td_phase = 0;
                        static auto mp_td_t0 = std::chrono::steady_clock::now();
                        if( mp_td_phase == 0 ) {
                            mp_td_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: tiedown spawn" );
                            ++mp_td_phase;
                            sent = false;
                        } else {
                            const long long mp_td_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_td_t0 ).count();
                            if( mp_td_phase == 1 && mp_td_ms > 2500 ) {
                                mp_client_dispatch_action( ACTION_EXAMINE, "", "" );
                                mp_inv_log( "test: tiedown examine" );
                                ++mp_td_phase;
                                sent = false;
                            } else if( mp_td_phase == 2 && mp_td_ms > 6000 ) {
                                netplay::client_send_intent( "test_tiedown_verify", 0, {} );
                                mp_inv_log( "test: tiedown verify" );
                                ++mp_td_phase;
                                sent = false;
                            } else if( mp_td_phase == 3 && mp_td_ms > 9000 ) {
                                mp_inv_log( "test: tiedown done" );
                                ++mp_td_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "harness_test" ) {
                        static int mp_hn_phase = 0;
                        static auto mp_hn_t0 = std::chrono::steady_clock::now();
                        if( mp_hn_phase == 0 ) {
                            mp_hn_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: harness spawn" );
                            ++mp_hn_phase;
                            sent = false;
                        } else {
                            const long long mp_hn_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_hn_t0 ).count();
                            if( mp_hn_phase == 1 && mp_hn_ms > 2500 ) {
                                mp_client_dispatch_action( ACTION_EXAMINE, "", "" );
                                mp_inv_log( "test: harness examine" );
                                ++mp_hn_phase;
                                sent = false;
                            } else if( mp_hn_phase == 2 && mp_hn_ms > 6000 ) {
                                netplay::client_send_intent( "test_harness_verify", 0, {} );
                                mp_inv_log( "test: harness verify" );
                                ++mp_hn_phase;
                                sent = false;
                            } else if( mp_hn_phase == 3 && mp_hn_ms > 9000 ) {
                                mp_inv_log( "test: harness done" );
                                ++mp_hn_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "capture_test" ) {
                        static int mp_cp_phase = 0;
                        static auto mp_cp_t0 = std::chrono::steady_clock::now();
                        if( mp_cp_phase == 0 ) {
                            mp_cp_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: capture spawn" );
                            ++mp_cp_phase;
                            sent = false;
                        } else {
                            const long long mp_cp_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_cp_t0 ).count();
                            if( mp_cp_phase == 1 && mp_cp_ms > 2500 ) {
                                mp_client_dispatch_action( ACTION_EXAMINE, "", "" );
                                mp_inv_log( "test: capture examine" );
                                ++mp_cp_phase;
                                sent = false;
                            } else if( mp_cp_phase == 2 && mp_cp_ms > 6000 ) {
                                netplay::client_send_intent( "test_capture_verify", 0, {} );
                                mp_inv_log( "test: capture verify" );
                                ++mp_cp_phase;
                                sent = false;
                            } else if( mp_cp_phase == 3 && mp_cp_ms > 9000 ) {
                                mp_inv_log( "test: capture done" );
                                ++mp_cp_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "bikerack_test" ) {
                        static int mp_br_phase = 0;
                        static auto mp_br_t0 = std::chrono::steady_clock::now();
                        if( mp_br_phase == 0 ) {
                            mp_br_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: bikerack spawn" );
                            ++mp_br_phase;
                            sent = false;
                        } else {
                            const long long mp_br_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_br_t0 ).count();
                            if( mp_br_phase == 1 && mp_br_ms > 2500 ) {
                                mp_client_dispatch_action( ACTION_EXAMINE, "", "" );
                                mp_inv_log( "test: bikerack examine" );
                                ++mp_br_phase;
                                sent = false;
                            } else if( mp_br_phase == 2 && mp_br_ms > 6000 ) {
                                netplay::client_send_intent( "test_bikerack_verify", 0, {} );
                                mp_inv_log( "test: bikerack verify" );
                                ++mp_br_phase;
                                sent = false;
                            } else if( mp_br_phase == 3 && mp_br_ms > 9000 ) {
                                mp_inv_log( "test: bikerack done" );
                                ++mp_br_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "pet_test" ) {
                        static int mp_pet_phase = 0;
                        static auto mp_pet_t0 = std::chrono::steady_clock::now();
                        if( mp_pet_phase == 0 ) {
                            mp_pet_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: pet spawn" );
                            ++mp_pet_phase;
                            sent = false;
                        } else {
                            const long long mp_pet_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_pet_t0 ).count();
                            if( mp_pet_phase == 1 && mp_pet_ms > 2500 ) {
                                netplay::client_send_intent( "examine_at", 0, { 1, 1 } );
                                mp_inv_log( "test: pet examine" );
                                ++mp_pet_phase;
                                sent = false;
                            } else if( mp_pet_phase == 2 && mp_pet_ms > 6000 ) {
                                netplay::client_send_intent( "test_pet_verify", 0, {} );
                                mp_inv_log( "test: pet verify" );
                                ++mp_pet_phase;
                                sent = false;
                            } else if( mp_pet_phase == 3 && mp_pet_ms > 9000 ) {
                                mp_inv_log( "test: pet done" );
                                ++mp_pet_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "suggest_test" ) {
                        static int mp_sg_phase = 0;
                        static auto mp_sg_t0 = std::chrono::steady_clock::now();
                        if( mp_sg_phase == 0 ) {
                            mp_sg_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: suggest spawn" );
                            ++mp_sg_phase;
                            sent = false;
                        } else {
                            const long long mp_sg_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_sg_t0 ).count();
                            if( mp_sg_phase == 1 && mp_sg_ms > 2500 ) {
                                const std::vector<action_id> sug =
                                    mp_client_suggested_actions();
                                std::string ids;
                                for( const action_id a : sug ) {
                                    if( !ids.empty() ) {
                                        ids += ",";
                                    }
                                    ids += std::to_string( static_cast<int>( a ) );
                                }
                                mp_inv_log( string_format( "test suggest n=%d ids=%s",
                                                           static_cast<int>( sug.size() ),
                                                           ids.c_str() ) );
                                ++mp_sg_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "item_menu_test" ) {
                        static int mp_im_phase = 0;
                        static auto mp_im_t0 = std::chrono::steady_clock::now();
                        if( mp_im_phase == 0 ) {
                            mp_im_t0 = std::chrono::steady_clock::now();
                            mp_inv_log( "test: item menu wait" );
                            ++mp_im_phase;
                            sent = false;
                        } else {
                            const long long mp_im_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_im_t0 ).count();
                            if( mp_im_phase == 1 && mp_im_ms > 2500 ) {
                                const item_location loc = get_avatar().get_wielded_item();
                                if( loc ) {
                                    const std::string uid =
                                        loc->get_var( "mp_uid", std::string() );
                                    mp_inv_log( "test: item menu open" );
                                    g->inventory_item_menu( loc );
                                    netplay::client_send_intent( "test_item_menu_verify",
                                                                 0, {}, uid );
                                    mp_inv_log( string_format( "test: item menu action uid=%s",
                                                               uid.c_str() ) );
                                } else {
                                    mp_inv_log( "test: item menu no wielded item" );
                                }
                                ++mp_im_phase;
                                sent = false;
                            } else if( mp_im_phase == 2 && mp_im_ms > 6000 ) {
                                mp_inv_log( "test: item menu done" );
                                ++mp_im_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "npc_test" ) {
                        static int mp_npc_phase = 0;
                        static auto mp_npc_t0 = std::chrono::steady_clock::now();
                        if( mp_npc_phase == 0 ) {
                            mp_npc_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: npc spawn" );
                            ++mp_npc_phase;
                            sent = false;
                        } else {
                            const long long mp_npc_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_npc_t0 ).count();
                            if( mp_npc_phase == 1 && mp_npc_ms > 2500 ) {
                                // The NPC fixture is at avatar +1,+1; the car
                                // spawned for the test would win the automatic
                                // examine direction.
                                netplay::client_send_intent( "examine_at", 0, { 1, 1 } );
                                mp_inv_log( "test: npc examine" );
                                ++mp_npc_phase;
                                sent = false;
                            } else if( mp_npc_phase == 2 && mp_npc_ms > 6000 ) {
                                netplay::client_send_intent( "test_npc_verify", 0, {} );
                                mp_inv_log( "test: npc verify" );
                                ++mp_npc_phase;
                                sent = false;
                            } else if( mp_npc_phase == 3 && mp_npc_ms > 9000 ) {
                                mp_inv_log( "test: npc done" );
                                ++mp_npc_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "dialogue_test" ) {
                        static int mp_dlg_phase = 0;
                        static auto mp_dlg_t0 = std::chrono::steady_clock::now();
                        if( mp_dlg_phase == 0 ) {
                            mp_dlg_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: dialogue spawn" );
                            ++mp_dlg_phase;
                            sent = false;
                        } else {
                            const long long mp_dlg_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_dlg_t0 ).count();
                            if( mp_dlg_phase == 1 && mp_dlg_ms > 2500 ) {
                                netplay::client_send_intent( "examine_at", 0, { 1, 1 } );
                                mp_inv_log( "test: dialogue examine" );
                                ++mp_dlg_phase;
                                sent = false;
                            } else if( mp_dlg_phase == 2 && mp_dlg_ms > 8000 ) {
                                mp_inv_log( "test: dialogue done" );
                                ++mp_dlg_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "computer_test" ) {
                        static int mp_comp_phase = 0;
                        static auto mp_comp_t0 = std::chrono::steady_clock::now();
                        if( mp_comp_phase == 0 ) {
                            mp_comp_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: computer spawn" );
                            ++mp_comp_phase;
                            sent = false;
                        } else {
                            const long long mp_comp_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_comp_t0 ).count();
                            if( mp_comp_phase == 1 && mp_comp_ms > 2500 ) {
                                netplay::client_send_intent( "examine_at", 0, { 1, 1 } );
                                mp_inv_log( "test: computer examine" );
                                ++mp_comp_phase;
                                sent = false;
                            } else if( mp_comp_phase == 2 && mp_comp_ms > 8000 ) {
                                mp_inv_log( "test: computer done" );
                                ++mp_comp_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "char_parity" ) {
                        static int mp_cp_phase = 0;
                        static auto mp_cp_t0 = std::chrono::steady_clock::now();
                        const auto log_client_facts = []( const char *tag ) {
                            avatar &you = get_avatar();
                            const bodypart_id arm( "arm_l" );
                            const SkillLevel &fab =
                                you.get_skill_level_object( skill_id( "fabrication" ) );
                            const recipe_id wp( "water_purifier" );
                            const bool knows_wp = wp.is_valid() &&
                                                  you.knows_recipe( &wp.obj() );
                            mp_inv_log( string_format(
                                            "test char %s: arm_l=%d/%d hp=%d pain=%d "
                                            "morale=%d focus=%d fab=%d/%d recipes=%d wp=%d book=%d",
                                            tag,
                                            you.get_part_hp_cur( arm ),
                                            you.get_part_hp_max( arm ), you.get_hp(),
                                            you.get_pain(), you.get_morale_level(),
                                            you.get_focus(), fab.level(), fab.exercise( true ),
                                            static_cast<int>(
                                                you.get_learned_recipes().size() ),
                                            knows_wp ? 1 : 0,
                                            you.has_identified(
                                                itype_id( "manual_electronics" ) ) ? 1 : 0 ) );
                        };
                        if( mp_cp_phase == 0 ) {
                            mp_cp_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_char_parity_prep", 0, {} );
                            mp_inv_log( "test: char parity prep" );
                            ++mp_cp_phase;
                            sent = false;
                        } else {
                            const long long mp_cp_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_cp_t0 ).count();
                            if( mp_cp_phase == 1 && mp_cp_ms > 4000 ) {
                                log_client_facts( "client-before" );
                                netplay::client_send_intent( "test_char_parity_identify", 0, {} );
                                ++mp_cp_phase;
                                sent = false;
                            } else if( mp_cp_phase == 2 && mp_cp_ms > 8000 ) {
                                log_client_facts( "client-after" );
                                netplay::client_send_intent( "test_char_parity_verify", 0, {} );
                                ++mp_cp_phase;
                                sent = false;
                            } else if( mp_cp_phase == 3 && mp_cp_ms > 10000 ) {
                                mp_inv_log( "test: char parity done" );
                                ++mp_cp_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "trade_test" ) {
                        static int mp_tr_phase = 0;
                        static auto mp_tr_t0 = std::chrono::steady_clock::now();
                        static std::string mp_tr_uid;
                        if( mp_tr_phase == 0 ) {
                            mp_tr_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: trade spawn" );
                            ++mp_tr_phase;
                            sent = false;
                        } else {
                            const long long mp_tr_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_tr_t0 ).count();
                            if( mp_tr_phase == 1 && mp_tr_ms > 2500 ) {
                                const item_location loc = get_avatar().get_wielded_item();
                                if( loc ) {
                                    mp_tr_uid = loc->get_var( "mp_uid", std::string() );
                                }
                                netplay::client_send_intent( "trade_native", 0, { 1, 1 } );
                                mp_inv_log( string_format( "test: trade native uid=%s",
                                                           mp_tr_uid.c_str() ) );
                                ++mp_tr_phase;
                                sent = false;
                            } else if( mp_tr_phase == 2 && mp_tr_ms > 7000 ) {
                                const char *auto_trade =
                                    std::getenv( "DDA_MP_TEST_NATIVE_TRADE_AUTO" );
                                const bool buying = auto_trade != nullptr &&
                                                    std::string( auto_trade ) == "buy";
                                netplay::client_send_intent(
                                    buying ? "test_trade_buy_verify" : "test_trade_verify",
                                    0, {}, buying ? mp_test_auto_trade_uid : mp_tr_uid );
                                mp_inv_log( buying ? "test: trade buy verify" :
                                            "test: trade verify" );
                                ++mp_tr_phase;
                                sent = false;
                            } else if( mp_tr_phase == 3 && mp_tr_ms > 10000 ) {
                                mp_inv_log( "test: trade done" );
                                ++mp_tr_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "trade_remote_test" ) {
                        static int mp_trr_phase = 0;
                        static auto mp_trr_t0 = std::chrono::steady_clock::now();
                        static auto mp_trr_last = std::chrono::steady_clock::now() -
                                                  std::chrono::seconds( 10 );
                        const char *mode_env =
                            std::getenv( "DDA_MP_TEST_TRADE_REMOTE_MODE" );
                        const int mode = mode_env != nullptr && mode_env[0] != '\0'
                                         ? std::atoi( mode_env ) : 0;
                        const auto mp_trr_now = std::chrono::steady_clock::now();
                        if( mp_trr_phase == 0 ) {
                            mp_trr_t0 = mp_trr_now;
                            mp_trr_last = mp_trr_now;
                            mp_trr_phase = 1;
                            sent = false;
                        } else {
                            const long long mp_trr_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    mp_trr_now - mp_trr_t0 ).count();
                            if( mp_trr_phase == 1 && mp_trr_ms > 6000 &&
                                mp_trr_ms < 12000 &&
                                mp_trr_now - mp_trr_last > std::chrono::seconds( 3 ) ) {
                                // NPCs can finish loading a few seconds after
                                // the avatar is ready; setup is idempotent.
                                mp_trr_last = mp_trr_now;
                                netplay::client_send_intent(
                                    "test_trade_remote_setup", 0, { mode } );
                                mp_inv_log( string_format(
                                                "test: trade remote setup mode=%d", mode ) );
                                sent = false;
                            } else if( mp_trr_phase == 1 && mp_trr_ms > 12000 ) {
                                if( std::getenv( "DDA_MP_TEST_TRADE_REMOTE" ) == nullptr ) {
                                    netplay::client_send_intent( "trade_native", 0, { 1, 1 } );
                                    mp_inv_log( "test: trade remote native" );
                                } else {
                                    mp_inv_log( "test: trade remote event from setup" );
                                }
                                mp_trr_phase = 2;
                                sent = false;
                            } else if( mp_trr_phase == 2 && mp_trr_ms > 16000 ) {
                                netplay::client_send_intent(
                                    "test_trade_remote_verify", 0, { 1, 1, mode },
                                    mp_test_auto_trade_uid );
                                mp_inv_log( string_format(
                                                "test: trade remote verify uid=%s",
                                                mp_test_auto_trade_uid.c_str() ) );
                                mp_trr_phase = 3;
                                sent = false;
                            } else if( mp_trr_phase == 3 && mp_trr_ms > 19000 ) {
                                mp_inv_log( "test: trade remote done" );
                                mp_trr_phase = 4;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "mission_ui_test" ) {
                        static int mp_mu_phase = 0;
                        static auto mp_mu_t0 = std::chrono::steady_clock::now();
                        if( mp_mu_phase == 0 ) {
                            mp_mu_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_mission_ui_spawn", 0, {} );
                            mp_inv_log( "test: mission ui spawn" );
                            ++mp_mu_phase;
                            sent = false;
                        } else {
                            const long long mp_mu_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_mu_t0 ).count();
                            if( mp_mu_phase == 1 && mp_mu_ms > 6000 ) {
                                mp_inv_log( "test: mission ui done" );
                                ++mp_mu_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "examine_adjacent_test" ) {
                        static int mp_ea_phase = 0;
                        static auto mp_ea_t0 = std::chrono::steady_clock::now();
                        if( mp_ea_phase == 0 ) {
                            mp_ea_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: examine adjacent spawn" );
                            ++mp_ea_phase;
                            sent = false;
                        } else {
                            const long long mp_ea_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_ea_t0 ).count();
                            if( mp_ea_phase == 1 && mp_ea_ms > 3000 ) {
                                mp_client_dispatch_action( ACTION_EXAMINE, "", "" );
                                mp_inv_log( "test: examine adjacent action" );
                                ++mp_ea_phase;
                                sent = false;
                            } else if( mp_ea_phase == 2 && mp_ea_ms > 6000 ) {
                                netplay::client_send_intent( "vehicle_menu_here", 0,
                                                             { -128, -128 } );
                                mp_inv_log( "test: examine adjacent retry" );
                                ++mp_ea_phase;
                                sent = false;
                            } else if( mp_ea_phase == 3 && mp_ea_ms > 12000 ) {
                                mp_inv_log( "test: examine adjacent done" );
                                ++mp_ea_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "wield" ) {
                        // Carried items live inside container pockets, so walk
                        // the top-level location tree instead of inv_dump().
                        sent = false;
                        avatar &you = get_avatar();
                        const item_location mirror_wielded =
                            you.get_wielded_item();
                        const std::string wielded_uid =
                            mirror_wielded ?
                            mirror_wielded->get_var( "mp_uid", std::string() ) :
                            std::string();
                        for( item_location &top : you.top_items_loc() ) {
                            if( !top ) {
                                continue;
                            }
                            top.visit_items( [&]( const item_location & il ) {
                                if( !il || il->typeId() != itype_id( "knife_combat" ) ) {
                                    return VisitResponse::NEXT;
                                }
                                const std::string uid =
                                    il->get_var( "mp_uid", std::string() );
                                if( uid.empty() || uid == wielded_uid ) {
                                    return VisitResponse::NEXT;
                                }
                                netplay::client_send_inventory_uid( uid, 'w' );
                                sent = true;
                                return VisitResponse::ABORT;
                            } );
                            if( sent ) {
                                break;
                            }
                        }
                        if( sent ) {
                            mp_inv_log( "action: wield from mirror" );
                        }
                    } else if( action_name == "trade" ) {
                        mp_run_trade(
                            "0" "\x1f" "0" "\x1f" "0" "\x1f" "0" "\x1f"
                            "0" "\x1e" "Test item" "\x1e" "100"
                            "\x1e" "1" "\x1e" "0" "\x1f"
                            "1" "\x1e" "Second item" "\x1e" "250" "\x1e" "1" "\x1e" "0" );
                    } else if( action_name == "morale" ) {
                        mp_client_dispatch_action( ACTION_MORALE, "", "" );
                    } else if( action_name == "haul" ) {
                        netplay::client_send_intent( "haul_toggle", 0, {} );
                    } else if( action_name == "vehicle_info" ) {
                        netplay::client_send_intent( "vehicle_info", 0, {} );
                    } else if( action_name == "vehicle_info_native" ) {
                        // DDA MP v4.0a-381: exercise the native veh_interact
                        // routing of the client action-menu row.
                        mp_client_dispatch_action( MP_ACTION_VEHICLE_INFO, "", "" );
                    } else if( action_name == "vehicle_parts_native" ) {
                        mp_client_dispatch_action( MP_ACTION_VEHICLE_PARTS, "", "" );
                    } else if( action_name == "vehicle_rename" ) {
                        if( get_map().veh_at( get_avatar().pos_bub() ) ) {
                            netplay::client_send_intent( "vehicle_rename", 0, {},
                                                         "Netplay Test Car" );
                        } else {
                            sent = false;
                        }
                    } else if( action_name == "vehicle_remove" ) {
                        if( const optional_vpart_position mp_vp =
                                get_map().veh_at( get_avatar().pos_bub() ) ) {
                            const vehicle &mp_veh = mp_vp->vehicle();
                            if( mp_veh.part_count() > 0 ) {
                                netplay::client_send_intent(
                                    "vehicle_remove", 0,
                                    { mp_veh.part_count() - 1 } );
                            } else {
                                sent = false;
                            }
                        } else {
                            sent = false;
                        }
                    } else if( action_name == "vehicle_unload" ) {
                        if( get_map().veh_at( get_avatar().pos_bub() ) ) {
                            netplay::client_send_intent( "vehicle_unload", 0, {} );
                        } else {
                            sent = false;
                        }
                    } else if( action_name == "vehicle_siphon" ) {
                        if( const optional_vpart_position mp_vp =
                                get_map().veh_at( get_avatar().pos_bub() ) ) {
                            const vehicle &mp_veh = mp_vp->vehicle();
                            int tank = -1;
                            for( int i = 0; i < mp_veh.part_count(); ++i ) {
                                const vehicle_part &pt = mp_veh.part( i );
                                if( pt.is_tank() && !pt.get_base().empty() &&
                                    pt.get_base().only_item().made_of( phase_id::LIQUID ) ) {
                                    tank = i;
                                    break;
                                }
                            }
                            if( tank >= 0 ) {
                                netplay::client_send_intent( "vehicle_siphon", 0, { tank } );
                            } else {
                                sent = false;
                            }
                        } else {
                            sent = false;
                        }
                    } else if( action_name == "vehicle_shape" ) {
                        if( const optional_vpart_position mp_vp =
                                get_map().veh_at( get_avatar().pos_bub() ) ) {
                            const vehicle &mp_veh = mp_vp->vehicle();
                            std::string variant;
                            int part_idx = -1;
                            for( int i = 0; i < mp_veh.part_count() && part_idx < 0; ++i ) {
                                const vehicle_part &pt = mp_veh.part( i );
                                for( const auto &v : pt.info().variants ) {
                                    if( v.first != pt.variant ) {
                                        variant = v.first;
                                        part_idx = i;
                                        break;
                                    }
                                }
                            }
                            if( part_idx >= 0 ) {
                                netplay::client_send_intent( "vehicle_shape", 0,
                                                             { part_idx }, variant );
                            } else {
                                sent = false;
                            }
                        } else {
                            sent = false;
                        }
                    } else if( action_name == "vehicle_crew" ) {
                        if( const optional_vpart_position mp_vp =
                                get_map().veh_at( get_avatar().pos_bub() ) ) {
                            const vehicle &mp_veh = mp_vp->vehicle();
                            int seat = -1;
                            for( int i = 0; i < mp_veh.part_count(); ++i ) {
                                if( mp_veh.part( i ).is_seat() ) {
                                    seat = i;
                                    break;
                                }
                            }
                            if( seat >= 0 ) {
                                netplay::client_send_intent( "vehicle_crew", 0, { seat, 0 } );
                            } else {
                                sent = false;
                            }
                        } else {
                            sent = false;
                        }
                    } else if( action_name == "vehicle_install" ) {
                        if( get_map().veh_at( get_avatar().pos_bub() ) ) {
                            netplay::client_send_intent( "vehicle_install", 0,
                                                         { 0, 0 }, "beeper" );
                        } else {
                            sent = false;
                        }
                    } else if( action_name == "vehicle_suite" ) {
                        static int mp_suite_step = 0;
                        static std::chrono::steady_clock::time_point mp_suite_last{};
                        if( const optional_vpart_position mp_vp =
                                get_map().veh_at( get_avatar().pos_bub() ) ) {
                            const auto mp_suite_now = std::chrono::steady_clock::now();
                            if( mp_suite_step == 0 ||
                                mp_suite_now - mp_suite_last >= std::chrono::milliseconds( 700 ) ) {
                                mp_suite_last = mp_suite_now;
                                const vehicle &mp_veh = mp_vp->vehicle();
                                if( mp_suite_step == 0 ) {
                                    netplay::client_send_intent( "vehicle_unload", 0, {} );
                                    ++mp_suite_step;
                                } else if( mp_suite_step == 1 ) {
                                    std::string variant;
                                    int shape_idx = -1;
                                    for( int i = 0; i < mp_veh.part_count() && shape_idx < 0; ++i ) {
                                        const vehicle_part &pt = mp_veh.part( i );
                                        for( const auto &v : pt.info().variants ) {
                                            if( v.first != pt.variant ) {
                                                variant = v.first;
                                                shape_idx = i;
                                                break;
                                            }
                                        }
                                    }
                                    if( shape_idx >= 0 ) {
                                        netplay::client_send_intent( "vehicle_shape", 0,
                                                                     { shape_idx }, variant );
                                    }
                                    ++mp_suite_step;
                                } else if( mp_suite_step == 2 ) {
                                    int seat = -1;
                                    for( int i = 0; i < mp_veh.part_count(); ++i ) {
                                        if( mp_veh.part( i ).is_seat() ) {
                                            seat = i;
                                            break;
                                        }
                                    }
                                    if( seat >= 0 ) {
                                        netplay::client_send_intent( "vehicle_crew", 0,
                                                                     { seat, 0 } );
                                    }
                                    ++mp_suite_step;
                                } else if( mp_suite_step == 3 ) {
                                    netplay::client_send_intent( "vehicle_install", 0,
                                                                 { 0, 0 }, "beeper" );
                                    ++mp_suite_step;
                                } else if( mp_suite_step == 4 ) {
                                    int tank = -1;
                                    for( int i = 0; i < mp_veh.part_count(); ++i ) {
                                        const vehicle_part &pt = mp_veh.part( i );
                                        if( pt.is_tank() && !pt.get_base().empty() &&
                                            pt.get_base().only_item().made_of( phase_id::LIQUID ) ) {
                                            tank = i;
                                            break;
                                        }
                                    }
                                    if( tank >= 0 ) {
                                        // DDA MP v4.0a-308: exercise the
                                        // container-uid siphon path with the
                                        // first suitable carried container.
                                        std::string mp_siphon_uid;
                                        const item &mp_siphon_base =
                                            mp_veh.part( tank ).get_base();
                                        if( !mp_siphon_base.empty() ) {
                                            item mp_siphon_liquid(
                                                mp_siphon_base.legacy_front() );
                                            get_avatar().visit_items(
                                            [&]( const item_location &il ) {
                                                if( !il || !il->is_watertight_container() ) {
                                                    return VisitResponse::NEXT;
                                                }
                                                const std::string uid = il->get_var(
                                                                            "mp_uid", std::string() );
                                                if( !uid.empty() &&
                                                    il->get_remaining_capacity_for_liquid(
                                                        mp_siphon_liquid, false ) > 0 ) {
                                                    mp_siphon_uid = uid;
                                                    return VisitResponse::ABORT;
                                                }
                                                return VisitResponse::NEXT;
                                            } );
                                        }
                                        netplay::client_send_intent( "vehicle_siphon", 0,
                                                                     { tank }, mp_siphon_uid );
                                    }
                                    ++mp_suite_step;
                                }
                                // Keep this hook active until every suite step
                                // has been sent; the outer one-shot flag only
                                // latches when `sent` stays true.
                                sent = mp_suite_step > 4;
                            } else {
                                sent = false;
                            }
                        } else {
                            sent = false;
                        }
                    } else if( action_name == "vehicle_refuel" ) {
                        netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                    } else if( action_name == "vehicle_parts" ) {
                        netplay::client_send_intent( "test_vehicle_parts", 0, {} );
                    } else if( action_name == "vehicle_repair" ) {
                        netplay::client_send_intent( "test_vehicle_repair", 0, {} );
                    } else if( action_name == "grab" ) {
                        netplay::client_send_intent( "test_grab_start", 0, {} );
                    } else if( action_name == "grab_drag" ) {
                        netplay::client_send_intent( "test_grab_drag", 0, {} );
                    } else if( action_name == "movement_mode_native" ) {
                        // DDA MP test hook: exercise the stock picker. The
                        // harness sets DDA_MP_TEST_MOVEMENT_PICK to the row
                        // retval (mode index, 1027 for cycle, -1 to cancel).
                        mp_run_movement_mode();
                        mp_inv_log( "test: movement mode native" );
                    } else if( action_name == "movement" ) {
                        netplay::client_send_intent( "movement_mode", 0, {}, "run" );
                    } else if( action_name == "sort_armor" ) {
                        std::vector<item *> items;
                        get_avatar().worn.inv_dump( items );
                        std::string data;
                        for( auto rit = items.rbegin(); rit != items.rend(); ++rit ) {
                            if( *rit == nullptr ) {
                                continue;
                            }
                            const std::string uid =
                                ( *rit )->get_var( "mp_uid", std::string() );
                            if( uid.empty() ) {
                                continue;
                            }
                            if( !data.empty() ) {
                                data += ',';
                            }
                            data += uid;
                        }
                        if( data.empty() ) {
                            sent = false;
                        } else {
                            netplay::client_send_intent( "sort_armor", 0, {}, data );
                        }
                    } else if( action_name == "dir_drop" ) {
                        sent = false;
                        for( item *it : get_avatar().inv_dump() ) {
                            if( it == nullptr ) {
                                continue;
                            }
                            const std::string uid = it->get_var( "mp_uid", std::string() );
                            if( !uid.empty() ) {
                                netplay::client_send_inventory_uid( uid, 'F', {}, { 1, 0 } );
                                sent = true;
                                break;
                            }
                        }
                    } else if( action_name == "zones" ) {
                        netplay::client_send_intent( "zones", 0, {} );
                    } else if( action_name == "zones_test" ) {
                        netplay::client_send_intent( "zones", 0, {} );
                        mp_inv_log( "test: zones request" );
                    } else if( action_name == "save_test" ) {
                        static int mp_sv_phase = 0;
                        static auto mp_sv_t0 = std::chrono::steady_clock::now();
                        static auto mp_sv_last = std::chrono::steady_clock::now() -
                                                 std::chrono::seconds( 10 );
                        const auto mp_sv_now = std::chrono::steady_clock::now();
                        if( mp_sv_phase == 0 ) {
                            mp_sv_t0 = mp_sv_now;
                            mp_sv_last = mp_sv_now;
                            mp_inv_log( "test: save maps wait" );
                            mp_sv_phase = 1;
                            sent = false;
                        } else if( mp_sv_now - mp_sv_t0 < std::chrono::seconds( 20 ) ) {
                            if( mp_sv_now - mp_sv_last > std::chrono::seconds( 3 ) ) {
                                mp_sv_last = mp_sv_now;
                                netplay::client_send_intent( "test_save_maps", 0, {} );
                                mp_inv_log( "test: save maps request" );
                            }
                            sent = false;
                        } else {
                            mp_inv_log( "test: save maps done" );
                            mp_sv_phase = 2;
                            sent = true;
                        }
                    } else if( action_name == "uid_test" ) {
                        static int mp_uid_phase = 0;
                        static auto mp_uid_t0 = std::chrono::steady_clock::now();
                        if( mp_uid_phase == 0 ) {
                            mp_uid_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_uid_split", 0, {} );
                            mp_inv_log( "test: uid split request" );
                            ++mp_uid_phase;
                            sent = false;
                        } else {
                            const long long mp_uid_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_uid_t0 ).count();
                            if( mp_uid_phase == 1 && mp_uid_ms > 4000 ) {
                                mp_inv_log( "test: uid split done" );
                                ++mp_uid_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "multi_field" ) {
                        // DDA MP v4.0a-366: host puts fd_blood + fd_smoke on
                        // one adjacent tile; the mirror must keep both.
                        static int mp_mf_phase = 0;
                        static auto mp_mf_t0 = std::chrono::steady_clock::now();
                        if( mp_mf_phase == 0 ) {
                            mp_mf_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_multi_field", 0, {} );
                            mp_inv_log( "test: multi field request" );
                            ++mp_mf_phase;
                            sent = false;
                        } else {
                            const long long mp_mf_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_mf_t0 ).count();
                            if( mp_mf_phase == 1 && mp_mf_ms > 3000 ) {
                                const tripoint_bub_ms p =
                                    get_avatar().pos_bub() + tripoint_rel_ms( 1, 0, 0 );
                                int blood = 0;
                                int smoke = 0;
                                unsigned fields = 0;
                                if( get_map().inbounds( p ) ) {
                                    const field &fld = get_map().field_at( p );
                                    fields = fld.field_count();
                                    for( const auto &fp : fld ) {
                                        if( fp.second.get_field_type() == fd_blood.id() ) {
                                            blood = fp.second.get_field_intensity();
                                        } else if( fp.second.get_field_type() ==
                                                   fd_smoke.id() ) {
                                            smoke = fp.second.get_field_intensity();
                                        }
                                    }
                                }
                                const bool ok = blood == 1 && smoke == 2;
                                mp_inv_log( string_format(
                                                "test multi field client fields=%u blood=%d "
                                                "smoke=%d ok=%d", fields, blood, smoke,
                                                ok ? 1 : 0 ) );
                                ++mp_mf_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "frame_invalidate" ) {
                        // DDA MP v4.0a-367: the host puts a rock + blood on the
                        // avatar tile; after shifting the interest frame east
                        // the client must not keep either of them.
                        static int mp_fi_phase = 0;
                        static auto mp_fi_t0 = std::chrono::steady_clock::now();
                        if( mp_fi_phase == 0 ) {
                            mp_fi_t0 = std::chrono::steady_clock::now();
                            netplay::client_request_snapshot( 0, 0, 0 );
                            netplay::client_send_intent( "test_frame_invalidate", 0, {} );
                            mp_inv_log( "test: frame invalidate setup" );
                            ++mp_fi_phase;
                            sent = false;
                        } else {
                            const long long mp_fi_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_fi_t0 ).count();
                            if( mp_fi_phase == 1 && mp_fi_ms > 2500 ) {
                                const tripoint_bub_ms p = get_avatar().pos_bub();
                                const int items = static_cast<int>( get_map().i_at( p ).size() );
                                const unsigned fields = get_map().field_at( p ).field_count();
                                mp_inv_log( string_format(
                                                "test frame invalidate before items=%d fields=%u",
                                                items, fields ) );
                                netplay::client_request_snapshot( 30, 0, 0 );
                                mp_inv_log( "test: frame invalidate shift" );
                                ++mp_fi_phase;
                                sent = false;
                            } else if( mp_fi_phase == 2 && mp_fi_ms > 5500 ) {
                                const tripoint_bub_ms p = get_avatar().pos_bub();
                                const int items = static_cast<int>( get_map().i_at( p ).size() );
                                const unsigned fields = get_map().field_at( p ).field_count();
                                const bool ok = items == 0 && fields == 0;
                                mp_inv_log( string_format(
                                                "test frame invalidate after items=%d fields=%u ok=%d",
                                                items, fields, ok ? 1 : 0 ) );
                                netplay::client_request_snapshot( 0, 0, 0 );
                                ++mp_fi_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "item_state" ) {
                        // DDA MP v4.0a-368: host places mp_test_tool with
                        // charges=42, rot=1_hours, active=true on the avatar
                        // tile; the mirror must reproduce the compact state.
                        static int mp_is_phase = 0;
                        static auto mp_is_t0 = std::chrono::steady_clock::now();
                        if( mp_is_phase == 0 ) {
                            mp_is_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_item_state", 0, {} );
                            mp_inv_log( "test: item state request" );
                            ++mp_is_phase;
                            sent = false;
                        } else {
                            const long long mp_is_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_is_t0 ).count();
                            if( mp_is_phase == 1 && mp_is_ms > 3000 ) {
                                const tripoint_bub_ms p = get_avatar().pos_bub();
                                int charges = -1;
                                int rot = -1;
                                int active = -1;
                                int count = 0;
                                bool found = false;
                                if( get_map().inbounds( p ) ) {
                                    for( const item &it : get_map().i_at( p ) ) {
                                        ++count;
                                        if( it.typeId() == itype_id( "mp_test_tool" ) ) {
                                            found = true;
                                            charges = it.charges;
                                            rot = to_turns<int>( it.get_rot() );
                                            active = it.active ? 1 : 0;
                                            break;
                                        }
                                    }
                                }
                                const bool ok = found && charges == 42 &&
                                                rot == to_turns<int>( 1_hours ) && active == 1;
                                mp_inv_log( string_format(
                                                "test item state client count=%d found=%d "
                                                "charges=%d rot=%d active=%d ok=%d",
                                                count, found ? 1 : 0, charges, rot, active,
                                                ok ? 1 : 0 ) );
                                ++mp_is_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "item_contents" ) {
                        // DDA MP v4.0a-369: compact metadata first, then the
                        // on-demand full item JSON with the magazine contents.
                        static int mp_ic_phase = 0;
                        static auto mp_ic_t0 = std::chrono::steady_clock::now();
                        static std::string mp_ic_uid;
                        if( mp_ic_phase == 0 ) {
                            mp_ic_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_item_contents", 0, {} );
                            mp_inv_log( "test: item contents setup" );
                            ++mp_ic_phase;
                            sent = false;
                        } else {
                            const long long mp_ic_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_ic_t0 ).count();
                            if( mp_ic_phase == 1 && mp_ic_ms > 3000 ) {
                                const tripoint_bub_ms p = get_avatar().pos_bub();
                                std::string uid;
                                std::string ammo;
                                std::string remaining;
                                int contents = -1;
                                if( get_map().inbounds( p ) ) {
                                    for( const item &it : get_map().i_at( p ) ) {
                                        uid = it.get_var( "mp_ground_uid", std::string() );
                                        if( uid.empty() ) {
                                            continue;
                                        }
                                        ammo = it.get_var( "mp_ammo", std::string() );
                                        remaining = it.get_var( "mp_ammo_remaining", std::string() );
                                        contents = static_cast<int>( it.get_contents().size() );
                                        break;
                                    }
                                }
                                mp_ic_uid = uid;
                                mp_inv_log( string_format(
                                                "test item contents compact uid=%s ammo=%s "
                                                "remaining=%s contents=%d",
                                                uid.c_str(), ammo.c_str(), remaining.c_str(),
                                                contents ) );
                                if( !uid.empty() ) {
                                    netplay::client_send_intent( "item_json", 0, {}, uid );
                                }
                                ++mp_ic_phase;
                                sent = false;
                            } else if( mp_ic_phase == 2 && mp_ic_ms > 6000 ) {
                                const tripoint_bub_ms p = get_avatar().pos_bub();
                                std::string uid;
                                std::string owner;
                                std::string ammo;
                                int remaining = -1;
                                int contents = -1;
                                if( get_map().inbounds( p ) ) {
                                    for( const item &it : get_map().i_at( p ) ) {
                                        if( it.get_var( "mp_ground_uid", std::string() ) !=
                                            mp_ic_uid ) {
                                            continue;
                                        }
                                        uid = mp_ic_uid;
                                        owner = it.get_owner().str();
                                        ammo = it.ammo_current().str();
                                        remaining = it.ammo_remaining();
                                        contents = static_cast<int>( it.get_contents().size() );
                                        break;
                                    }
                                }
                                const bool ok = !uid.empty() &&
                                                owner == "your_followers" &&
                                                ammo == "556" && remaining == 7 &&
                                                contents > 0;
                                mp_inv_log( string_format(
                                                "test item contents full uid=%s owner=%s "
                                                "ammo=%s remaining=%d contents=%d ok=%d",
                                                uid.c_str(), owner.c_str(), ammo.c_str(),
                                                remaining, contents, ok ? 1 : 0 ) );
                                ++mp_ic_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "look_item_contents" ) {
                        // DDA MP v4.0a-370: the native look panel itself must
                        // request the full item tree for the cursor tile.
                        static int mp_lic_phase = 0;
                        static auto mp_lic_t0 = std::chrono::steady_clock::now();
                        if( mp_lic_phase == 0 ) {
                            mp_lic_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_item_contents", 0, {} );
                            mp_inv_log( "test: look item contents setup" );
                            ++mp_lic_phase;
                            sent = false;
                        } else {
                            const long long mp_lic_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_lic_t0 ).count();
                            if( mp_lic_phase == 1 && mp_lic_ms > 3000 ) {
                                mp_cursor = mp_cursor_mode::look;
                                mp_cursor_dx = 0;
                                mp_cursor_dy = 0;
                                mp_view_dz = 0;
                                mp_inv_log( "test: look item contents open" );
                                ++mp_lic_phase;
                                sent = false;
                            } else if( mp_lic_phase == 2 && mp_lic_ms > 6500 ) {
                                const tripoint_bub_ms p = get_avatar().pos_bub();
                                std::string uid;
                                std::string owner;
                                std::string ammo;
                                int remaining = -1;
                                int contents = -1;
                                if( get_map().inbounds( p ) ) {
                                    for( const item &it : get_map().i_at( p ) ) {
                                        uid = it.get_var( "mp_ground_uid", std::string() );
                                        if( uid.empty() ) {
                                            continue;
                                        }
                                        owner = it.get_owner().str();
                                        ammo = it.ammo_current().str();
                                        remaining = it.ammo_remaining();
                                        contents = static_cast<int>( it.get_contents().size() );
                                        break;
                                    }
                                }
                                const bool ok = !uid.empty() &&
                                                owner == "your_followers" &&
                                                ammo == "556" && remaining == 7 &&
                                                contents > 0;
                                mp_inv_log( string_format(
                                                "test look item contents uid=%s owner=%s "
                                                "ammo=%s remaining=%d contents=%d ok=%d",
                                                uid.c_str(), owner.c_str(), ammo.c_str(),
                                                remaining, contents, ok ? 1 : 0 ) );
                                mp_cursor = mp_cursor_mode::none;
                                mp_cursor_dx = 0;
                                mp_cursor_dy = 0;
                                ++mp_lic_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "creature_state" ) {
                        // DDA MP v4.0a-371: host spawns a zombie and an NPC
                        // with known HP/effects/equipment; check the mirror.
                        static int mp_cs_phase = 0;
                        static auto mp_cs_t0 = std::chrono::steady_clock::now();
                        if( mp_cs_phase == 0 ) {
                            mp_cs_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_creature_state", 0, {} );
                            mp_inv_log( "test: creature state request" );
                            ++mp_cs_phase;
                            sent = false;
                        } else {
                            const long long mp_cs_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_cs_t0 ).count();
                            if( mp_cs_phase == 1 && mp_cs_ms > 3000 ) {
                                int mon_hp = -1;
                                int mon_stun = 0;
                                int mon_att = -1;
                                unsigned int mon_seed = 0;
                                bool mon_found = false;
                                for( monster &mon : g->all_monsters() ) {
                                    if( mon.type == nullptr ||
                                        mon.type->id != mtype_id( "mon_zombie" ) ) {
                                        continue;
                                    }
                                    if( mon.get_hp() != 37 ) {
                                        continue;
                                    }
                                    mon_found = true;
                                    mon_hp = mon.get_hp();
                                    mon_stun = mon.has_effect( efftype_id( "stunned" ) ) ? 1 : 0;
                                    mon_att = static_cast<int>( mon.attitude_to( get_avatar() ) );
                                    // DDA MP v4.0a-378: the host's stable
                                    // sprite seed must survive the mirror.
                                    mon_seed = mon.mp_sprite_seed;
                                    break;
                                }
                                int npc_arm = -1;
                                int npc_stun = 0;
                                int npc_att = -1;
                                int npc_worn = 0;
                                std::string npc_wield;
                                bool npc_found = false;
                                for( npc &guy : g->all_npcs() ) {
                                    if( !guy.has_effect( efftype_id( "stunned" ) ) ) {
                                        continue;
                                    }
                                    item_location w = guy.get_wielded_item();
                                    if( !w || w->typeId() != itype_id( "screwdriver" ) ) {
                                        continue;
                                    }
                                    npc_found = true;
                                    npc_arm = guy.get_part_hp_cur( bodypart_id( "arm_l" ) );
                                    npc_stun = guy.has_effect( efftype_id( "stunned" ) ) ? 1 : 0;
                                    npc_att = static_cast<int>( guy.get_attitude() );
                                    npc_wield = w->typeId().str();
                                    npc_worn = guy.worn.amount_worn( itype_id( "backpack" ) );
                                    break;
                                }
                                int list_mon = 0;
                                int list_npc = 0;
                                monster_visible_info &mv = get_avatar().get_mon_visible();
                                for( const auto &dir : mv.unique_mons ) {
                                    for( const auto &entry : dir ) {
                                        list_mon += entry.second;
                                    }
                                }
                                for( const auto &dir : mv.unique_types ) {
                                    list_npc += static_cast<int>( dir.size() );
                                }
                                const bool ok = mon_found && mon_hp == 37 &&
                                                mon_seed != 0 &&
                                                mon_stun == 1 &&
                                                mon_att == static_cast<int>(
                                                    Creature::Attitude::HOSTILE ) &&
                                                npc_found && npc_arm == 7 &&
                                                npc_stun == 1 &&
                                                npc_att == static_cast<int>( NPCATT_NULL ) &&
                                                npc_wield == "screwdriver" &&
                                                npc_worn == 1 &&
                                                list_mon > 0 && list_npc > 0;
                                mp_inv_log( string_format(
                                                "test creature client mon=%d hp=%d "
                                                "stunned=%d attitude=%d seed=%u npc=%d arm_l=%d "
                                                "stunned=%d wield=%s worn=%d attitude=%d "
                                                "list_mon=%d list_npc=%d ok=%d",
                                                mon_found ? 1 : 0, mon_hp, mon_stun,
                                                mon_att, mon_seed, npc_found ? 1 : 0, npc_arm,
                                                npc_stun, npc_wield.c_str(), npc_worn,
                                                npc_att, list_mon, list_npc, ok ? 1 : 0 ) );
                                ++mp_cs_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "mirror_hash" ) {
                        // DDA MP v4.0a-372: force a field-bearing frame, then
                        // compare the host checksum with the applied mirror.
                        static int mp_mh_phase = 0;
                        static auto mp_mh_t0 = std::chrono::steady_clock::now();
                        if( mp_mh_phase == 0 ) {
                            mp_mh_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_multi_field", 0, {} );
                            netplay::client_send_intent( "test_creature_state", 0, {} );
                            // Spawn/refuel a car without opening the parts menu.
                            netplay::client_send_intent( "test_vehicle_refuel", 0, {} );
                            mp_inv_log( "test: mirror hash request" );
                            ++mp_mh_phase;
                            sent = false;
                        } else {
                            const long long mp_mh_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_mh_t0 ).count();
                            if( mp_mh_phase == 1 && mp_mh_ms > 3000 ) {
                                const bool ok = mp_last_mirror_hash_host != 0 &&
                                                mp_last_mirror_hash_ok;
                                mp_inv_log( string_format(
                                                "test mirror hash host=%llx client=%llx ok=%d",
                                                static_cast<unsigned long long>(
                                                    mp_last_mirror_hash_host ),
                                                static_cast<unsigned long long>(
                                                    mp_last_mirror_hash_client ),
                                                ok ? 1 : 0 ) );
                                ++mp_mh_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "revision" ) {
                        // DDA MP v4.0a-373: trigger a fresh frame and verify
                        // per-session snapshot revisions are contiguous.
                        static int mp_rv_phase = 0;
                        static auto mp_rv_t0 = std::chrono::steady_clock::now();
                        if( mp_rv_phase == 0 ) {
                            mp_rv_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_multi_field", 0, {} );
                            mp_inv_log( "test: revision request" );
                            ++mp_rv_phase;
                            sent = false;
                        } else {
                            const long long mp_rv_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_rv_t0 ).count();
                            if( mp_rv_phase == 1 && mp_rv_ms > 3000 ) {
                                const bool ok = mp_first_snapshot_revision != 0 &&
                                                mp_last_snapshot_revision >=
                                                mp_first_snapshot_revision &&
                                                mp_snapshot_revision_gaps == 0;
                                mp_inv_log( string_format(
                                                "test revision first=%u last=%u gaps=%d ok=%d",
                                                mp_first_snapshot_revision,
                                                mp_last_snapshot_revision,
                                                mp_snapshot_revision_gaps, ok ? 1 : 0 ) );
                                ++mp_rv_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "vehicle_mirror" ) {
                        // DDA MP v4.0a-374: spawn a visible car, request its
                        // full JSON on demand and verify a real vehicle object.
                        static int mp_vm_phase = 0;
                        static auto mp_vm_t0 = std::chrono::steady_clock::now();
                        static int mp_vm_dx = 0;
                        static int mp_vm_dy = 0;
                        static int mp_vm_dz = 0;
                        static bool mp_vm_already = false;
                        if( mp_vm_phase == 0 ) {
                            mp_vm_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_extra", 0, {} );
                            mp_inv_log( "test: vehicle mirror spawn" );
                            ++mp_vm_phase;
                            sent = false;
                        } else {
                            const long long mp_vm_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_vm_t0 ).count();
                            if( mp_vm_phase == 1 && mp_vm_ms > 3000 ) {
                                // test_vehicle_extra spawns the bicycle here.
                                mp_vm_dx = 2;
                                mp_vm_dy = 0;
                                mp_vm_dz = 0;
                                const tripoint_bub_ms bp =
                                    get_avatar().pos_bub() +
                                    tripoint_rel_ms( mp_vm_dx, mp_vm_dy, mp_vm_dz );
                                mp_vm_already = get_map().inbounds( bp ) &&
                                                get_map().veh_at( bp ).has_value();
                                netplay::client_send_intent(
                                    "vehicle_json", 0,
                                    { mp_vm_dx, mp_vm_dy, mp_vm_dz } );
                                mp_inv_log( string_format(
                                                "test: vehicle mirror request %d,%d,%d "
                                                "already=%d",
                                                mp_vm_dx, mp_vm_dy, mp_vm_dz,
                                                mp_vm_already ? 1 : 0 ) );
                                ++mp_vm_phase;
                                sent = false;
                            } else if( mp_vm_phase == 2 && mp_vm_ms > 6000 ) {
                                const tripoint_bub_ms p =
                                    get_avatar().pos_bub() +
                                    tripoint_rel_ms( mp_vm_dx, mp_vm_dy, mp_vm_dz );
                                int parts = 0;
                                bool found = false;
                                if( get_map().inbounds( p ) ) {
                                    if( const optional_vpart_position vp =
                                            get_map().veh_at( p ) ) {
                                        parts = vp->vehicle().part_count();
                                        found = true;
                                    }
                                }
                                const bool hash_ok = mp_last_vehicle_hash_host == 0 ||
                                                     mp_last_vehicle_hash_ok;
                                const bool ok = found && parts > 0 &&
                                                !mp_vm_already && hash_ok;
                                mp_inv_log( string_format(
                                                "test vehicle mirror pos=%d,%d parts=%d "
                                                "already=%d hash=%llx/%llx ok=%d",
                                                p.x(), p.y(), parts,
                                                mp_vm_already ? 1 : 0,
                                                static_cast<unsigned long long>(
                                                    mp_last_vehicle_hash_host ),
                                                static_cast<unsigned long long>(
                                                    mp_last_vehicle_hash_client ),
                                                ok ? 1 : 0 ) );
                                ++mp_vm_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "vehicle_extra_ttl" ) {
                        // DDA MP v4.0a-377: an extra vehicle must disappear
                        // from the mirror once the host stops streaming its
                        // parts (destroyed / left the interest range).
                        static int mp_vt_phase = 0;
                        static auto mp_vt_t0 = std::chrono::steady_clock::now();
                        static bool mp_vt_already = false;
                        static int mp_vt_parts = 0;
                        if( mp_vt_phase == 0 ) {
                            mp_vt_t0 = std::chrono::steady_clock::now();
                            netplay::client_send_intent( "test_vehicle_extra", 0, {} );
                            mp_inv_log( "test: vehicle extra ttl spawn" );
                            ++mp_vt_phase;
                            sent = false;
                        } else {
                            const long long mp_vt_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_vt_t0 ).count();
                            const tripoint_bub_ms p = get_avatar().pos_bub() +
                                                      tripoint_rel_ms( 2, 0, 0 );
                            if( mp_vt_phase == 1 && mp_vt_ms > 3000 ) {
                                mp_vt_already = get_map().inbounds( p ) &&
                                                get_map().veh_at( p ).has_value();
                                netplay::client_send_intent( "vehicle_json", 0,
                                                             { 2, 0, 0 } );
                                mp_inv_log( string_format(
                                                "test: vehicle extra ttl request already=%d",
                                                mp_vt_already ? 1 : 0 ) );
                                ++mp_vt_phase;
                                sent = false;
                            } else if( mp_vt_phase == 2 && mp_vt_ms > 6000 ) {
                                mp_vt_parts = 0;
                                if( get_map().inbounds( p ) ) {
                                    if( const optional_vpart_position vp =
                                            get_map().veh_at( p ) ) {
                                        mp_vt_parts = vp->vehicle().part_count();
                                    }
                                }
                                const bool pre_ok = !mp_vt_already &&
                                                    mp_vt_parts > 0 &&
                                                    ( mp_last_vehicle_hash_host == 0 ||
                                                      mp_last_vehicle_hash_ok );
                                mp_inv_log( string_format(
                                                "test vehicle extra ttl pre parts=%d "
                                                "hash_ok=%d already=%d ok=%d",
                                                mp_vt_parts,
                                                mp_last_vehicle_hash_ok ? 1 : 0,
                                                mp_vt_already ? 1 : 0,
                                                pre_ok ? 1 : 0 ) );
                                netplay::client_send_intent(
                                    "test_vehicle_extra_destroy", 0, {} );
                                ++mp_vt_phase;
                                sent = false;
                            } else if( mp_vt_phase >= 3 && mp_vt_phase <= 7 &&
                                       mp_vt_ms > 8000 +
                                       ( mp_vt_phase - 3 ) * 1000 ) {
                                netplay::client_request_snapshot();
                                mp_inv_log( string_format(
                                                "test: vehicle extra ttl snapshot %d",
                                                mp_vt_phase - 2 ) );
                                ++mp_vt_phase;
                                sent = false;
                            } else if( mp_vt_phase == 8 && mp_vt_ms > 14000 ) {
                                const bool present = get_map().inbounds( p ) &&
                                                     get_map().veh_at( p ).has_value();
                                int extras = 0;
                                for( const auto &kv : mp_extra_vehicles ) {
                                    extras += static_cast<int>( kv.second.size() );
                                }
                                const bool ok = mp_vt_parts > 0 && !present;
                                mp_inv_log( string_format(
                                                "test vehicle extra ttl pos=%d,%d "
                                                "was=%d present=%d extras=%d ok=%d",
                                                p.x(), p.y(), mp_vt_parts,
                                                present ? 1 : 0, extras,
                                                ok ? 1 : 0 ) );
                                ++mp_vt_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "body_test" ) {
                        static int mp_body_phase = 0;
                        static auto mp_body_t0 = std::chrono::steady_clock::now();
                        static auto mp_body_last = std::chrono::steady_clock::now() -
                                                   std::chrono::seconds( 10 );
                        const auto mp_body_now = std::chrono::steady_clock::now();
                        if( mp_body_phase == 0 ) {
                            mp_body_t0 = mp_body_now;
                            mp_body_last = mp_body_now;
                            netplay::client_send_intent( "test_body_setup", 0, {} );
                            mp_inv_log( "test: body setup request" );
                            mp_body_phase = 1;
                            sent = false;
                        } else {
                            const auto mp_body_elapsed = mp_body_now - mp_body_t0;
                            if( mp_body_phase < 3 &&
                                mp_body_elapsed < std::chrono::seconds( 18 ) &&
                                mp_body_now - mp_body_last > std::chrono::seconds( 3 ) ) {
                                // The join flow can rebind the avatar once; keep
                                // re-arming the scorching fixture until it sticks.
                                mp_body_last = mp_body_now;
                                netplay::client_send_intent( "test_body_setup", 0, {} );
                                mp_inv_log( "test: body setup retry" );
                                sent = false;
                            } else if( mp_body_phase < 3 &&
                                       mp_body_elapsed >= std::chrono::seconds( 40 ) ) {
                                netplay::client_send_intent( "test_body_verify", 0, {} );
                                mp_inv_log( "test: body verify request" );
                                mp_body_phase = 3;
                                sent = false;
                            } else if( mp_body_phase == 3 &&
                                       mp_body_elapsed >= std::chrono::seconds( 44 ) ) {
                                mp_inv_log( "test: body done" );
                                mp_body_phase = 4;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "prompt_timeout_test" ) {
                        static int mp_pt_phase = 0;
                        static auto mp_pt_t0 = std::chrono::steady_clock::now();
                        if( mp_pt_phase == 0 ) {
                            mp_pt_t0 = std::chrono::steady_clock::now();
                            mp_inv_log( "test: prompt timeout wait" );
                            ++mp_pt_phase;
                            sent = false;
                        } else {
                            const long long mp_pt_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_pt_t0 ).count();
                            if( mp_pt_phase == 1 && mp_pt_ms > 3000 ) {
                                netplay::client_send_intent( "test_prompt_timeout", 0, {} );
                                mp_inv_log( "test: prompt timeout request" );
                                ++mp_pt_phase;
                                sent = false;
                            } else if( mp_pt_phase == 2 && mp_pt_ms > 12000 ) {
                                mp_inv_log( "test: prompt timeout done" );
                                ++mp_pt_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "mission_rebind_test" ) {
                        static int mp_mr_phase = 0;
                        static auto mp_mr_t0 = std::chrono::steady_clock::now();
                        if( mp_mr_phase == 0 ) {
                            mp_mr_t0 = std::chrono::steady_clock::now();
                            mp_inv_log( "test: mission rebind wait" );
                            ++mp_mr_phase;
                            sent = false;
                        } else {
                            const long long mp_mr_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_mr_t0 ).count();
                            if( mp_mr_phase == 1 && mp_mr_ms > 3000 ) {
                                netplay::client_send_intent( "test_mission_rebind", 0, {} );
                                mp_inv_log( "test: mission rebind request" );
                                ++mp_mr_phase;
                                sent = false;
                            } else if( mp_mr_phase == 2 && mp_mr_ms > 8000 ) {
                                mp_inv_log( "test: mission rebind done" );
                                ++mp_mr_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "reconnect" ) {
                        mp_inv_log( "test: reconnect ready" );
                    } else if( action_name == "multiclient" ) {
                        static int mp_mc_phase = 0;
                        static auto mp_mc_t0 = std::chrono::steady_clock::now();
                        if( mp_mc_phase == 0 ) {
                            mp_mc_t0 = std::chrono::steady_clock::now();
                            mp_inv_log( "test: multiclient wait" );
                            ++mp_mc_phase;
                            sent = false;
                        } else {
                            const long long mp_mc_ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - mp_mc_t0 ).count();
                            if( ( mp_mc_phase == 1 && mp_mc_ms > 4000 ) ||
                                ( mp_mc_phase == 2 && mp_mc_ms > 9000 ) ||
                                ( mp_mc_phase == 3 && mp_mc_ms > 14000 ) ) {
                                netplay::client_send_intent( "test_multiclient_verify", 0, {} );
                                mp_inv_log( string_format( "test: multiclient verify %d",
                                                           mp_mc_phase ) );
                                ++mp_mc_phase;
                                sent = false;
                            } else if( mp_mc_phase == 4 && mp_mc_ms > 16000 ) {
                                mp_inv_log( "test: multiclient done" );
                                ++mp_mc_phase;
                                sent = true;
                            } else {
                                sent = false;
                            }
                        }
                    } else if( action_name == "suicide" ) {
                        netplay::client_send_intent( "suicide", 0, {} );
                    } else if( action_name == "autofeatures" ) {
                        netplay::client_send_client_action( ACTION_TOGGLE_AUTO_FEATURES );
                    } else if( action_name == "safemode" ) {
                        netplay::client_send_client_action( ACTION_TOGGLE_SAFEMODE );
                    } else if( action_name == "workout" ) {
                        netplay::client_send_intent( "workout", 0, { 1, 5 } );
                    } else if( action_name == "thief" ) {
                        netplay::client_send_client_action( ACTION_TOGGLE_THIEF_MODE );
                    } else if( action_name == "bionics" ) {
                        mp_client_dispatch_action( ACTION_BIONICS, "", "" );
                    } else if( action_name == "mutations" ) {
                        mp_client_dispatch_action( ACTION_MUTATIONS, "", "" );
                    } else if( action_name == "butcher" ) {
                        netplay::client_send_intent( "butcher", 0, { 0, 0 } );
                    } else if( action_name == "construct" ) {
                        netplay::client_send_intent( "construct", 0, { 1, 0 },
                                                     "board_up_window" );
                    } else if( action_name == "help" ) {
                        netplay::client_send_intent( "help", 0, {} );
                    } else if( action_name == "disassemble" ) {
                        // Address the first carried item by its host uid, exactly
                        // like the inventory item menu does. The mirror arrives
                        // with a status push, so retry until an item is there.
                        sent = false;
                        for( item *it : get_avatar().inv_dump() ) {
                            if( it == nullptr ) {
                                continue;
                            }
                            const std::string uid = it->get_var( "mp_uid", std::string() );
                            if( !uid.empty() ) {
                                netplay::client_send_inventory_uid( uid, 'D' );
                                sent = true;
                                break;
                            }
                        }
                    }
                    if( sent ) {
                        mp_test_action_once = true;
                        mp_inv_log( "test: client action " + action_name );
                    }
                }
            }
            // DDA MP test hook: exercise the zoom re-centre without a window
            // focus. The avatar must stay at the centre of the map area.
            if( const char *test_zoom = std::getenv( "DDA_MP_TEST_CLIENT_ZOOM" );
                test_zoom != nullptr && test_zoom[0] != '\0' ) {
                static bool mp_test_zoom_done = false;
                static auto mp_test_zoom_first_picture = std::chrono::steady_clock::time_point();
                if( !mp_test_zoom_done && mp_have_picture ) {
                    if( mp_test_zoom_first_picture.time_since_epoch().count() == 0 ) {
                        mp_test_zoom_first_picture = std::chrono::steady_clock::now();
                    }
                    if( std::chrono::steady_clock::now() - mp_test_zoom_first_picture >
                        std::chrono::seconds( 8 ) ) {
                        mp_test_zoom_done = true;
                        if( std::string( test_zoom ) == "out" ) {
                            g->zoom_out();
                        } else {
                            g->zoom_in();
                        }
                        netplay::client_request_snapshot();
                        mp_inv_log( "test: zoom applied" );
                    }
                }
            }
            // DDA MP test hook: exercise the pickup-tile chooser and its
            // highlight without stealing the window focus.
            if( const char *test_pick = std::getenv( "DDA_MP_TEST_CLIENT_PICKUP" );
                test_pick != nullptr && test_pick[0] != '\0' ) {
                static bool mp_test_pick_done = false;
                if( !mp_test_pick_done && mp_native_avatar_ready && mp_have_picture ) {
                    mp_test_pick_done = true;
                    netplay::client_send_client_action( ACTION_PICKUP );
                    mp_inv_log( "test: pickup key" );
                }
            }
            // DDA MP test hook: take control of the golf cart spawned by the
            // host test hook and drive forward, so engine start / pldrive can
            // be verified from netplay_control.log without a human client.
            if( const char *test_veh = std::getenv( "DDA_MP_TEST_CLIENT_VEHICLE" );
                test_veh != nullptr && test_veh[0] != '\0' ) {
                static bool mp_test_veh_started = false;
                static auto mp_test_veh_t0 = std::chrono::steady_clock::now();
                static int mp_test_veh_phase = 0;
                if( !mp_test_veh_started && mp_have_picture && mp_native_avatar_ready ) {
                    mp_test_veh_started = true;
                    mp_test_veh_t0 = std::chrono::steady_clock::now();
                    mp_inv_log( "test: vehicle hook start" );
                }
                if( mp_test_veh_started ) {
                    const auto mp_veh_now = std::chrono::steady_clock::now();
                    const long long mp_veh_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            mp_veh_now - mp_test_veh_t0 ).count();
                    if( mp_test_veh_phase == 0 && mp_veh_ms > 1500 ) {
                        mp_test_veh_phase = 1;
                        netplay::client_send_client_action( ACTION_CONTROL_VEHICLE );
                        mp_inv_log( "test: vehicle control" );
                    } else if( mp_test_veh_phase >= 1 && mp_test_veh_phase <= 4 ) {
                        const long long next_at = 2500 + ( mp_test_veh_phase - 1 ) * 1500;
                        if( mp_veh_ms > next_at ) {
                            key_event mp_veh_ke;
                            mp_veh_ke.code = 3; // UP / accelerate
                            client_send_keys( { mp_veh_ke } );
                            mp_inv_log( string_format( "test: vehicle forward %d",
                                                       mp_test_veh_phase ) );
                            ++mp_test_veh_phase;
                        }
                    } else if( mp_test_veh_phase == 5 && mp_veh_ms > 8500 ) {
                        mp_test_veh_phase = 6;
                        netplay::client_send_intent( "autoattack", 0, {} );
                        mp_inv_log( "test: vehicle pass 1 (tab)" );
                    } else if( mp_test_veh_phase == 6 && mp_veh_ms > 9500 ) {
                        mp_test_veh_phase = 7;
                        netplay::client_send_intent( "autoattack", 0, {} );
                        mp_inv_log( "test: vehicle pass 2 (tab)" );
                    } else if( mp_test_veh_phase == 7 && mp_veh_ms > 10500 ) {
                        mp_test_veh_phase = 8;
                        netplay::client_send_intent( "autoattack", 0, {} );
                        mp_inv_log( "test: vehicle pass 3 (tab)" );
                    } else if( mp_test_veh_phase == 8 && mp_veh_ms > 11500 ) {
                        mp_test_veh_phase = 9;
                        key_event mp_turn_ke;
                        mp_turn_ke.code = 1; // LEFT / steer
                        client_send_keys( { mp_turn_ke } );
                        mp_inv_log( "test: vehicle turn left" );
                    } else if( mp_test_veh_phase == 9 && mp_veh_ms > 12500 ) {
                        mp_test_veh_phase = 10;
                        key_event mp_turn_ke;
                        mp_turn_ke.code = 2; // RIGHT / steer
                        client_send_keys( { mp_turn_ke } );
                        mp_inv_log( "test: vehicle turn right" );
                    } else if( mp_test_veh_phase == 10 && mp_veh_ms > 13500 ) {
                        mp_test_veh_phase = 11;
                        netplay::client_send_intent( "autoattack", 0, {} );
                        mp_inv_log( "test: vehicle turn pass (tab)" );
                    } else if( mp_test_veh_phase == 11 && mp_veh_ms > 14500 ) {
                        mp_test_veh_phase = 12;
                        mp_client_vehicle_control( ACTION_CONTROL_VEHICLE );
                        mp_inv_log( "test: vehicle menu key" );
                    } else if( mp_test_veh_phase == 12 && mp_veh_ms > 15500 ) {
                        mp_test_veh_phase = 13;
                        netplay::client_send_intent( "vehicle_handbrake", 0, {} );
                        mp_inv_log( "test: vehicle handbrake" );
                    } else if( mp_test_veh_phase == 13 && mp_veh_ms > 16500 ) {
                        mp_test_veh_phase = 14;
                        netplay::client_send_intent( "vehicle_horn", 0, {} );
                        mp_inv_log( "test: vehicle horn" );
                    } else if( mp_test_veh_phase == 14 && mp_veh_ms > 17500 ) {
                        mp_test_veh_phase = 15;
                        netplay::client_send_intent( "vehicle_toggle_tracking", 0, {} );
                        mp_inv_log( "test: vehicle tracking" );
                    } else if( mp_test_veh_phase == 15 && mp_veh_ms > 18500 ) {
                        mp_test_veh_phase = 16;
                        netplay::client_send_intent( "vehicle_release", 0, {} );
                        mp_inv_log( "test: vehicle release" );
                    } else if( mp_test_veh_phase == 16 && mp_veh_ms > 20500 ) {
                        mp_test_veh_phase = 17;
                        mp_inv_log( "test: vehicle menu done" );
                    }
                }
            }
            // DDA MP test hook: one fresh cart at a fixed cruise target. Used
            // to verify the camera offset and driving at different speeds.
            if( const char *test_speed = std::getenv( "DDA_MP_TEST_CLIENT_VEHICLE_SPEED" );
                test_speed != nullptr && test_speed[0] != '\0' ) {
                const int mp_sp_target = std::atoi( test_speed );
                const int mp_sp_ups = std::max( 1, std::min( 10, mp_sp_target / 400 ) );
                static bool mp_sp_started = false;
                static auto mp_sp_t0 = std::chrono::steady_clock::now();
                static int mp_sp_phase = 0;
                if( !mp_sp_started && mp_have_picture && mp_native_avatar_ready ) {
                    mp_sp_started = true;
                    mp_sp_t0 = std::chrono::steady_clock::now();
                    mp_inv_log( string_format( "test: speed scenario target=%d ups=%d",
                                               mp_sp_target, mp_sp_ups ) );
                }
                if( mp_sp_started ) {
                    const long long mp_sp_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - mp_sp_t0 ).count();
                    if( mp_sp_phase == 0 && mp_sp_ms > 1500 ) {
                        mp_sp_phase = 1;
                        netplay::client_send_client_action( ACTION_CONTROL_VEHICLE );
                        mp_inv_log( "test: speed control" );
                    } else if( mp_sp_phase >= 1 && mp_sp_phase <= mp_sp_ups ) {
                        const long long at = 2000 + ( mp_sp_phase - 1 ) * 400;
                        if( mp_sp_ms > at ) {
                            key_event mp_sp_ke;
                            mp_sp_ke.code = 3; // UP / accelerate
                            client_send_keys( { mp_sp_ke } );
                            mp_inv_log( string_format( "test: speed up %d", mp_sp_phase ) );
                            ++mp_sp_phase;
                        }
                    } else {
                        const long long mp_sp_base = 2000 + mp_sp_ups * 400;
                        if( mp_sp_phase == mp_sp_ups + 1 && mp_sp_ms > mp_sp_base + 800 ) {
                            ++mp_sp_phase;
                            netplay::client_send_intent( "autoattack", 0, {} );
                            mp_inv_log( "test: speed pass 1" );
                        } else if( mp_sp_phase == mp_sp_ups + 2 &&
                                   mp_sp_ms > mp_sp_base + 1800 ) {
                            ++mp_sp_phase;
                            netplay::client_send_intent( "autoattack", 0, {} );
                            mp_inv_log( "test: speed pass 2" );
                        } else if( mp_sp_phase == mp_sp_ups + 3 &&
                                   mp_sp_ms > mp_sp_base + 2800 ) {
                            ++mp_sp_phase;
                            netplay::client_send_intent( "vehicle_handbrake", 0, {} );
                            mp_inv_log( "test: speed handbrake" );
                        } else if( mp_sp_phase == mp_sp_ups + 4 &&
                                   mp_sp_ms > mp_sp_base + 3800 ) {
                            ++mp_sp_phase;
                            netplay::client_send_intent( "autoattack", 0, {} );
                            mp_inv_log( "test: speed decay 1" );
                        } else if( mp_sp_phase == mp_sp_ups + 5 &&
                                   mp_sp_ms > mp_sp_base + 4800 ) {
                            ++mp_sp_phase;
                            netplay::client_send_intent( "autoattack", 0, {} );
                            mp_inv_log( "test: speed decay 2" );
                        } else if( mp_sp_phase == mp_sp_ups + 6 &&
                                   mp_sp_ms > mp_sp_base + 5800 ) {
                            ++mp_sp_phase;
                            mp_inv_log( "test: speed done" );
                        }
                    }
                }
            }
            // DDA MP test hook: exercise the host-built vehicle interact menu
            // end to end (take control, request menu; mp_run_vehicle_menu's
            // DDA_MP_TEST_VEHICLE_MENU picks rows).
            if( const char *test_int = std::getenv( "DDA_MP_TEST_VEHICLE_INTERACT" );
                test_int != nullptr && test_int[0] != '\0' ) {
                static bool mp_int_started = false;
                static auto mp_int_t0 = std::chrono::steady_clock::now();
                static int mp_int_phase = 0;
                if( !mp_int_started && mp_have_picture && mp_native_avatar_ready ) {
                    mp_int_started = true;
                    mp_int_t0 = std::chrono::steady_clock::now();
                    mp_inv_log( "test: vehicle interact hook start" );
                }
                if( mp_int_started ) {
                    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now() - mp_int_t0 ).count();
                    if( mp_int_phase == 0 && ms > 1500 ) {
                        mp_int_phase = 1;
                        netplay::client_send_client_action( ACTION_CONTROL_VEHICLE );
                        mp_inv_log( "test: vehicle interact control" );
                    } else if( mp_int_phase == 1 && ms > 3000 ) {
                        mp_int_phase = 2;
                        netplay::client_send_intent( "vehicle_menu", 0, {} );
                        mp_inv_log( "test: vehicle interact menu request" );
                    } else if( mp_int_phase == 2 && ms > 12000 ) {
                        mp_int_phase = 3;
                        mp_inv_log( "test: vehicle interact done" );
                    }
                }
            }
            // DDA MP test hook: force the pickup-tile chooser on the client to
            // verify the tileset highlight rendering without host items.
            if( const char *test_ptiles = std::getenv( "DDA_MP_TEST_CLIENT_PICKTILES" );
                test_ptiles != nullptr && test_ptiles[0] != '\0' ) {
                static bool mp_test_ptiles_done = false;
                if( !mp_test_ptiles_done && mp_have_picture ) {
                    mp_test_ptiles_done = true;
                    mp_pick_tiles = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
                    mp_pick_gen = 1;
                    mp_pick_tiles_active = true;
                    mp_inv_log( "test: picktiles forced" );
                }
            }
            // DDA MP test hook: draw the throw reticle/info without a real
            // throw, so an automated run can verify the trajectory dots.
            if( const char *test_throw = std::getenv( "DDA_MP_TEST_CLIENT_THROW" );
                test_throw != nullptr && test_throw[0] != '\0' ) {
                static bool mp_test_throw_once = false;
                if( !mp_test_throw_once && mp_have_picture ) {
                    mp_test_throw_once = true;
                    mp_throw_active = true;
                    mp_throw_dx = 5;
                    mp_throw_dy = 0;
                    mp_inv_log( "test: throw cursor" );
                }
            }
            if( mp_map_open ) {
                // Full-screen map: any non-timeout key closes it.
                const std::string map_action = ctxt.handle_input();
                if( map_action != "TIMEOUT" ) {
                    mp_map_open = false;
                }
                continue;
            }
            // DDA MP v4.0a-331 test hook: a headless run cannot move the
            // cursor/keys, so drive the examine prompt before input blocks.
            if( mp_examine_prompt ) {
                if( const char *test_dir = std::getenv( "DDA_MP_TEST_EXAMINE_DIR" );
                    test_dir != nullptr && test_dir[0] != '\0' ) {
                    point off( 1, 0 );
                    if( std::string( test_dir ) == "auto" ) {
                        off = mp_examine_preferred_off( mp_examine_pickup )
                              .value_or( point( 1, 0 ) );
                    } else {
                        int tdx = 0;
                        int tdy = 0;
                        if( std::sscanf( test_dir, "%d,%d", &tdx, &tdy ) == 2 ) {
                            off = point( tdx, tdy );
                        }
                    }
                    netplay::client_send_intent( "examine_at", 0, { off.x, off.y },
                                                 mp_examine_pickup ? "pickup" : "" );
                    mp_inv_log( string_format( "examine_at testdir %d,%d pickup=%d",
                                               off.x, off.y, mp_examine_pickup ? 1 : 0 ) );
                    mp_examine_prompt = false;
                    mp_force_terrain_redraw();
                    continue;
                }
            }
            const std::string action = ctxt.handle_input();
            // DDA MP v4.0a-97: choose the tile to pick from (several tiles
            // with items): arrows cycle the candidates, ENTER confirms.
            if( mp_pick_tiles_active ) {
                const input_event mp_ev = ctxt.get_raw_input();
                const int mp_key = mp_ev.get_first_input();
                // Test hook: headless runs cannot press a direction key. Pick
                // the avatar's own tile when it is a candidate (the audit twins
                // are dropped there), else the first candidate.
                if( const char *auto_pick = std::getenv( "DDA_MP_TEST_PICKUP_AUTO" );
                    auto_pick != nullptr && auto_pick[0] != '\0' ) {
                    point chosen( 0, 0 );
                    bool have_chosen = false;
                    for( const point &c : mp_pick_tiles ) {
                        if( c.x == 0 && c.y == 0 ) {
                            chosen = c;
                            have_chosen = true;
                            break;
                        }
                    }
                    if( !have_chosen && !mp_pick_tiles.empty() ) {
                        chosen = mp_pick_tiles.front();
                        have_chosen = true;
                    }
                    if( have_chosen ) {
                        netplay::client_send_pickup_tile( mp_pick_gen, chosen.x, chosen.y );
                        mp_pick_tiles_active = false;
                        mp_tlog( string_format( "picktile: auto chose %d,%d",
                                                chosen.x, chosen.y ) );
                        mp_force_terrain_redraw();
                    }
                    continue;
                }
                if( mp_key == 27 || action == "QUIT" ) {
                    mp_pick_tiles_active = false;
                    mp_tlog( "picktile: cancelled" );
                    // Clear the brackets from the last drawn frame.
                    mp_force_terrain_redraw();
                    continue;
                }
                // Same as the host's choose_adjacent_highlight: every candidate
                // tile is highlighted and the movement key towards one of them
                // picks that tile.
                point dir( 0, 0 );
                bool have_dir = false;
                if( action == "UP" ) {
                    dir = point( 0, -1 );
                    have_dir = true;
                } else if( action == "DOWN" ) {
                    dir = point( 0, 1 );
                    have_dir = true;
                } else if( action == "LEFT" ) {
                    dir = point( -1, 0 );
                    have_dir = true;
                } else if( action == "RIGHT" ) {
                    dir = point( 1, 0 );
                    have_dir = true;
                } else if( action == "LEFTUP" ) {
                    dir = point( -1, -1 );
                    have_dir = true;
                } else if( action == "RIGHTUP" ) {
                    dir = point( 1, -1 );
                    have_dir = true;
                } else if( action == "LEFTDOWN" ) {
                    dir = point( -1, 1 );
                    have_dir = true;
                } else if( action == "RIGHTDOWN" ) {
                    dir = point( 1, 1 );
                    have_dir = true;
                }
                if( have_dir ) {
                    for( const point &c : mp_pick_tiles ) {
                        if( c == dir ) {
                            netplay::client_send_pickup_tile( mp_pick_gen, c.x, c.y );
                            mp_pick_tiles_active = false;
                            mp_tlog( string_format( "picktile: chose %d,%d", c.x, c.y ) );
                            mp_force_terrain_redraw();
                            break;
                        }
                    }
                }
                continue;
            }
            // DDA MP v4.0a-331: choose_adjacent_highlight for examine.
            if( mp_examine_prompt ) {
                const input_event mp_ex_ev = ctxt.get_raw_input();
                const int mp_ex_key = mp_ex_ev.get_first_input();
                if( mp_ex_key == 27 || action == "QUIT" ) {
                    mp_examine_prompt = false;
                    mp_force_terrain_redraw();
                    continue;
                }
                point mp_ex_dir( 0, 0 );
                bool mp_ex_have = false;
                if( action == "pause" || mp_ex_key == '5' ) {
                    mp_ex_dir = point( 0, 0 );
                    mp_ex_have = true;
                } else if( action == "UP" ) {
                    mp_ex_dir = point( 0, -1 );
                    mp_ex_have = true;
                } else if( action == "DOWN" ) {
                    mp_ex_dir = point( 0, 1 );
                    mp_ex_have = true;
                } else if( action == "LEFT" ) {
                    mp_ex_dir = point( -1, 0 );
                    mp_ex_have = true;
                } else if( action == "RIGHT" ) {
                    mp_ex_dir = point( 1, 0 );
                    mp_ex_have = true;
                } else if( action == "LEFTUP" ) {
                    mp_ex_dir = point( -1, -1 );
                    mp_ex_have = true;
                } else if( action == "RIGHTUP" ) {
                    mp_ex_dir = point( 1, -1 );
                    mp_ex_have = true;
                } else if( action == "LEFTDOWN" ) {
                    mp_ex_dir = point( -1, 1 );
                    mp_ex_have = true;
                } else if( action == "RIGHTDOWN" ) {
                    mp_ex_dir = point( 1, 1 );
                    mp_ex_have = true;
                }
                if( mp_ex_have ) {
                    netplay::client_send_intent( "examine_at", 0,
                                                 { mp_ex_dir.x, mp_ex_dir.y },
                                                 mp_examine_pickup ? "pickup" : "" );
                    mp_inv_log( string_format( "examine_at %d,%d pickup=%d",
                                               mp_ex_dir.x, mp_ex_dir.y,
                                               mp_examine_pickup ? 1 : 0 ) );
                    mp_examine_prompt = false;
                    mp_force_terrain_redraw();
                }
                continue;
            }
            // DDA MP v4.0a-150: look/fire cursor. Arrow keys move the reticle,
            // Enter confirms (fire sends the offset to the host), Esc cancels.
            if( mp_cursor != mp_cursor_mode::none ) {
                const input_event mp_ev = ctxt.get_raw_input();
                const int mp_key = mp_ev.get_first_input();
                if( mp_key == 27 || action == "QUIT" ||
                    ( mp_cursor == mp_cursor_mode::smash &&
                      ( action == "pause" || mp_key == '5' ) ) ) {
                    if( mp_cursor == mp_cursor_mode::look && mp_view_dz != 0 ) {
                        mp_view_dz = 0;
                        netplay::client_request_snapshot( mp_cursor_dx, mp_cursor_dy, 0 );
                    }
                    mp_fire_turret = false;
                    mp_fire_turret_mode = 0;
                    mp_cursor = mp_cursor_mode::none;
                    continue;
                }
                // The host's LOOK actions are not registered in the view
                // context; map the raw key through the same context the host
                // uses so the bottom hints are real controls.
                input_context lctxt( "LOOK", keyboard_mode::keycode );
                lctxt.register_action( "EXTENDED_DESCRIPTION" );
                lctxt.register_action( "TOGGLE_FAST_SCROLL" );
                lctxt.register_action( "LEVEL_UP" );
                lctxt.register_action( "LEVEL_DOWN" );
                const std::string look_act = lctxt.input_to_action( mp_ev );
                if( mp_cursor == mp_cursor_mode::look &&
                    ( look_act == "LEVEL_UP" || look_act == "LEVEL_DOWN" ) ) {
                    mp_view_dz = clamp( mp_view_dz + ( look_act == "LEVEL_UP" ? 1 : -1 ),
                                        -2, 2 );
                    netplay::client_request_snapshot( mp_cursor_dx, mp_cursor_dy, mp_view_dz );
                    continue;
                }
                if( look_act == "TOGGLE_FAST_SCROLL" ) {
                    mp_look_fast_scroll = !mp_look_fast_scroll;
                    continue;
                }
                if( look_act == "EXTENDED_DESCRIPTION" ) {
                    tripoint_abs_ms look_ap;
                    tripoint_bub_ms look_lp;
                    if( mp_cursor_target( snap, look_ap, look_lp ) ) {
                        try {
                            extended_description_window ext_desc( look_lp );
                            ext_desc.show();
                        } catch( ... ) {
                        }
                    }
                    continue;
                }
                const int mp_step = mp_look_fast_scroll
                                    ? std::max( 1, get_option<int>( "FAST_SCROLL_OFFSET" ) ) : 1;
                const bool mp_smash = mp_cursor == mp_cursor_mode::smash;
                auto mp_smash_move = [&]( int &v, int delta ) {
                    const int before = v;
                    v = clamp( v + delta, -1, 1 );
                    if( mp_cursor_dx == 0 && mp_cursor_dy == 0 ) {
                        v = before;
                    }
                };
                if( action == "UP" ) {
                    if( mp_smash ) {
                        mp_smash_move( mp_cursor_dy, -1 );
                    } else {
                        mp_cursor_dy -= mp_step;
                    }
                    continue;
                }
                if( action == "DOWN" ) {
                    if( mp_smash ) {
                        mp_smash_move( mp_cursor_dy, 1 );
                    } else {
                        mp_cursor_dy += mp_step;
                    }
                    continue;
                }
                if( action == "LEFT" ) {
                    if( mp_smash ) {
                        mp_smash_move( mp_cursor_dx, -1 );
                    } else {
                        mp_cursor_dx -= mp_step;
                    }
                    continue;
                }
                if( action == "RIGHT" ) {
                    if( mp_smash ) {
                        mp_smash_move( mp_cursor_dx, 1 );
                    } else {
                        mp_cursor_dx += mp_step;
                    }
                    continue;
                }
                if( action == "CONFIRM" || mp_key == '\n' || mp_key == '\r' ) {
                    if( mp_cursor == mp_cursor_mode::smash ) {
                        netplay::client_send_intent(
                            "smash", 0, { mp_cursor_dx, mp_cursor_dy } );
                        mp_inv_log( string_format( "smash: target %d,%d",
                                                   mp_cursor_dx, mp_cursor_dy ) );
                    } else if( mp_cursor == mp_cursor_mode::fire ) {
                        if( mp_fire_turret ) {
                            mp_send_turret_fire( mp_cursor_dx, mp_cursor_dy, mp_fire_turret_mode );
                            mp_fire_turret = false;
                            mp_fire_turret_mode = 0;
                        } else if( mp_fire_reach ) {
                            netplay::client_send_intent(
                                "reach_attack", 0, { mp_cursor_dx, mp_cursor_dy } );
                            mp_inv_log( string_format( "reach: target %d,%d",
                                                       mp_cursor_dx, mp_cursor_dy ) );
                        } else {
                            netplay::client_send_intent(
                                "fire", 0, { mp_cursor_dx, mp_cursor_dy, 1 } );
                            mp_inv_log( string_format( "fire: target %d,%d",
                                                       mp_cursor_dx, mp_cursor_dy ) );
                        }
                    } else if( mp_cursor == mp_cursor_mode::spell ) {
                        mp_last_spell = mp_pending_spell;
                        mp_last_spell_dx = mp_cursor_dx;
                        mp_last_spell_dy = mp_cursor_dy;
                        netplay::client_send_intent(
                            "cast_spell", 0, { mp_cursor_dx, mp_cursor_dy },
                            mp_pending_spell );
                        mp_inv_log( string_format( "spell: cast %s at %d,%d",
                                                   mp_pending_spell.c_str(),
                                                   mp_cursor_dx, mp_cursor_dy ) );
                    }
                    mp_cursor = mp_cursor_mode::none;
                    continue;
                }
                continue;
            }
            // DDA MP v4.0a-35: throw targeting (arrows move the crosshair).
            if( mp_throw_active ) {
                const input_event mp_ev = ctxt.get_raw_input();
                const int mp_key = mp_ev.get_first_input();
                if( mp_key == 27 || action == "QUIT" ) {
                    mp_throw_active = false;
                    mp_aim_text.clear();
                    mp_have_aim_panel = false;
                    continue;
                }
                if( mp_key == '0' ) { // host TARGET: CENTER -> target self
                    mp_throw_dx = 0;
                    mp_throw_dy = 0;
                    mp_client_aim_recalc();                    continue;
                }
                if( action == "UP" ) {
                    --mp_throw_dy;                    mp_client_aim_recalc();
                    continue;
                }
                if( action == "DOWN" ) {
                    ++mp_throw_dy;                    mp_client_aim_recalc();
                    continue;
                }
                if( action == "LEFT" ) {
                    --mp_throw_dx;                    mp_client_aim_recalc();
                    continue;
                }
                if( action == "RIGHT" ) {
                    ++mp_throw_dx;                    mp_client_aim_recalc();
                    continue;
                }
                if( action == "CONFIRM" || mp_key == '\n' || mp_key == '\r' ) {
                    netplay::client_send_inventory_uid(
                        mp_throw_uid, 't', {}, { mp_throw_dx, mp_throw_dy } );
                    mp_inv_log( string_format( "action: uid key=t target=%d,%d",
                                               mp_throw_dx, mp_throw_dy ) );
                    mp_throw_active = false;
                    continue;
                }
                continue;
            }
            // DDA MP v4.0a-16: inventory input is handled locally; orders are
            // not sent to the host while the window is open.
            if( mp_inv_open ) {
                const input_event mp_ev = ctxt.get_raw_input();
                const int mp_key = mp_ev.get_first_input();
                if( mp_key == 27 || mp_key == 'i' || mp_key == 'I' ||
                    action == "QUIT" ) {
                    mp_inv_open = false;
                    continue;
                }
                if( action == "UP" || mp_key == 'w' || mp_key == 'k' || mp_key == '8' ) {
                    mp_inv_sel = std::max( 0, mp_inv_sel - 1 );
                    continue;
                }
                if( action == "DOWN" || mp_key == 's' || mp_key == 'j' || mp_key == '2' ) {
                    ++mp_inv_sel;
                    continue;
                }
                if( mp_key == KEY_PPAGE ) {
                    mp_inv_sel = std::max( 0, mp_inv_sel - 10 );
                    continue;
                }
                if( mp_key == KEY_NPAGE ) {
                    mp_inv_sel += 10;
                    continue;
                }
                if( action == "LEFT" || action == "RIGHT" || mp_key == '\t' ) {
                    const bool to_carried = action == "RIGHT" ||
                                            ( mp_key == '\t' && mp_inv_sel < mp_inv_split );
                    mp_inv_sel = to_carried ? mp_inv_split : 0;
                    continue;
                }
                continue;
            }
            {
                const input_event mp_ev = ctxt.get_raw_input();
                const int mp_ch = mp_ev.get_first_input();
                if( mp_ch == 'i' || mp_ch == 'I' ) {
                    // DDA MP v4.0a-17: run the game's real inventory UI on a
                    // temporary copy built from the host's data. The legacy
                    // ImGui panel stays available for comparison via env.
                    if( mp_legacy_inventory_enabled() ) {
                        mp_inv_open = true;
                        mp_inv_scroll = 0;
                        mp_inv_sel = 0;
                    } else {
                        mp_run_host_inventory( mp_inv_text );
                    }
                    continue;
                }
                if( mp_ch == '@' ) {
                    mp_run_character_info( mp_char_json );
                    continue;
                }
                if( mp_ch == 'T' ) {
                    // DDA MP v4.0a-137/181: text chat to every player.
                    mp_run_client_chat();
                    continue;
                }
            }
            // DDA MP v4.0a-14: '.' / '5' passes the turn (WAIT action).
            {
                const input_event mp_ev = ctxt.get_raw_input();
                const int mp_ch = mp_ev.get_first_input();
                if( mp_ch == '.' || mp_ch == '5' ) {
                    key_event ke;
                    ke.code = 20;
                    client_send_keys( { ke } );
                    continue;
                }
            }
            if( action == "QUIT" ) {
                // DDA MP v4.0a-72: the client's own in-game main menu. Every
                // entry the host has and a remote player can use is here;
                // local settings UIs run on the client, action orders travel to
                // the host, and Disconnect replaces quit.
                const int mp_sel = mp_client_main_menu();
                if( mp_client_run_menu_entry( mp_sel, mp_inv_text, mp_char_json ) ) {
                    voluntary_quit = true;
                    break;
                }
                continue;
            }
            const long code = key_to_remote( action );
            if( code != 0 ) {
                key_event ke;
                ke.code = static_cast<uint32_t>( code );
                client_send_keys( { ke } );
                continue;
            }
            // DDA MP v4.0a-78: keys the view context does not consume are looked
            // up in the default game context, so the client reacts to the same
            // keys as the host. Client-local UIs run here; every other action
            // travels to the host as an action order (the host answers with a
            // message when its own bridge for it is not there yet).
            if( mp_key_action_parity() && action != "TIMEOUT" ) {
                const input_event mp_ev = ctxt.get_raw_input();
                input_context dctxt = get_default_mode_input_context();
                const std::string act_name = dctxt.input_to_action( mp_ev );
                if( !act_name.empty() ) {
                    const action_id mp_act = look_up_action( act_name );
                    switch( mp_act ) {
                        case ACTION_NULL:
                            continue;
                        case ACTION_MAIN_MENU: {
                            const int mp_sel = mp_client_main_menu();
                            if( mp_client_run_menu_entry( mp_sel, mp_inv_text,
                                                          mp_char_json ) ) {
                                voluntary_quit = true;
                            }
                            continue;
                        }
                        case ACTION_OPTIONS: {
                            ui_adaptor mp_ui_blocker( ui_adaptor::disable_uis_below{} );
                            get_options().show( true );
                            continue;
                        }
                        default:
                            // DDA MP v4.0a-181: one dispatcher for direct keys
                            // and the action menu, so both see the same local
                            // UIs and host orders.
                            mp_client_dispatch_action( static_cast<int>( mp_act ),
                                                       mp_inv_text, mp_char_json );
                            continue;
                    }
                }
            }
        }

        if( voluntary_quit ) {
            break;
        }
        if( netplay::client_kicked() ) {
            // DDA MP v4.0a-226: the host removed this client on purpose.
            // Explain why and return to the main menu without a reconnect
            // prompt.
            popup( "%s", netplay::fork_text( netplay::client_kick_reason().c_str() ) );
            break;
        }
        const std::string addr = client_last_address();
        if( addr.empty() || !ask_reconnect( addr ) ) {
            break;
        }
        if( !client_connect( addr ) ) {
            popup( netplay::fork_text( "Could not reconnect: the host is unreachable." ) );
            break;
        }
        fat_client_load_data();
        if( !client_is_connected() ) {
            const std::string reason = client_deny_reason();
            if( reason.empty() ) {
                popup( netplay::fork_text( "Connection refused: host unreachable." ) );
            } else {
                popup( string_format( netplay::fork_text( "Connection refused: %s" ), reason ) );
            }
            break;
        }
    }
    if( voluntary_quit ) {
        // Leave the session gracefully; the caller is otherwise responsible
        // for cleanup.
        netplay::client_disconnect();
    }
#if defined(TILES)
    tiles_destroy();
    // Wipe replay remnants so the menu / main UI starts from a clean buffer.
    netplay::tiles_backend_clear_screen( nullptr );
#endif
}

} // namespace netplay

