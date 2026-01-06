//
// Created by Vetle Hjelle on 9/14/2021.
//

#include "include/customtypes.h"
#include "include/ratchetron.h"
#include "include/syscall8.h"

#include <cell/pad.h>
#include <sys/sys_types.h>

typedef unsigned char BYTE;

// Commands
#define CMD_RESET   0x01
#define CMD_SPLIT   0x02
#define CMD_PAUSE   0x03
#define CMD_UNPAUSE 0x04

#define ADDR_QUITTING_HOOK  0x00013780
#define ADDR_QUITTING_VAL   0x01700000
#define ADDR_SOFTLOCKS      0x011C04C0
#define ADDR_VOX_HP         0x449BEAD0
#define ADDR_CUTSCENE_PTR   0x00B36DE8
#define ADDR_LOADING_PLANET 0x009C3240
// #define ADDR_REQUEST_PLANET 0x009C3240;
// #define ADDR_REQUEST_LOAD   0x00B0FD84;
#define ADDR_CURRENT_PLANET 0x0119353C
#define ADDR_TUTORIAL_FLAG  0x00B1F46C

#define PLANET_MAINMENU      0
#define PLANET_DREADZONE     1
#define PLANET_GHOST_STATION 14
#define PLANET_INTERIOR      15

#define PID_BAD UINT32_MAX

char prev_ingame;

unsigned int try_get_pid() {
    u32 pid_list[16];
    { system_call_3(SC_COBRA_SYSCALL8, SYSCALL8_OPCODE_PS3MAPI, PS3MAPI_OPCODE_GET_ALL_PROC_PID, (u64)pid_list); }
    if (pid_list[2] != 0) {
        return pid_list[2];
    }
    return PID_BAD;
}

typedef struct GameState {
    int   planet;
    int   loadPlanet;
    float voxHP;
    int   cutscenePtr;
    int   tutorialFlag;
    int   isLoading;
    char  quitRequested;
} GameState;

GameState get_current_gamestate(unsigned int pid) {
    GameState curr;
    if (IS_INGAME && pid != PID_BAD) {
        ps3mapi_get_memory(pid, ADDR_CURRENT_PLANET, (char*)&curr.planet, 4);
        ps3mapi_get_memory(pid, ADDR_LOADING_PLANET, (char*)&curr.loadPlanet, 4);
        ps3mapi_get_memory(pid, ADDR_VOX_HP, (char*)&curr.voxHP, 4);
        ps3mapi_get_memory(pid, ADDR_CUTSCENE_PTR, (char*)&curr.cutscenePtr, 4);
        ps3mapi_get_memory(pid, ADDR_TUTORIAL_FLAG, (char*)&curr.tutorialFlag, 4);
        ps3mapi_get_memory(pid, ADDR_LOADING_PLANET, (char*)&curr.isLoading, 4);
        ps3mapi_get_memory(pid, ADDR_QUITTING_VAL, (char*)&curr.quitRequested, 1);
    }
    return curr;
}

char reset_needed(GameState prev, GameState curr) {
    char started_loading = !prev.isLoading && curr.isLoading;
    return started_loading && !curr.tutorialFlag && curr.loadPlanet == 1;
}

char split_needed(GameState prev, GameState curr) {
    char did_planet_change = prev.loadPlanet != curr.loadPlanet;
    char did_load_from_menu = prev.loadPlanet == 0;
    char entering_interior = curr.loadPlanet == 15;
    // char 

    char on_interior = curr.planet == PLANET_INTERIOR;
    char cutscene_changed = !prev.cutscenePtr && curr.cutscenePtr;
    return on_interior && curr.voxHP < 0.0f && cutscene_changed;
}

void ps3mapi_thread(__attribute__((unused)) u64 arg)
{

    int core_minversion = 0;
    {
        system_call_2(SC_COBRA_SYSCALL8, SYSCALL8_OPCODE_PS3MAPI, PS3MAPI_OPCODE_GET_CORE_MINVERSION);
        core_minversion = (int)(p1);
    }

    // Check if ps3mapi core has a compatible min_version
    if(!((core_minversion != 0) && (PS3MAPI_CORE_MINVERSION == core_minversion))) {
        vshNotify_WithIcon(ICON_ERROR, (char *)"Internal PS3MAPI version not supported!");
        sys_ppu_thread_exit(1);
    }
    
    printf("rac4-autosplitter running!");
    list_s = slisten(APIPORT, 128);
    if (list_s < 0) {
        printf("list_s error: %d", list_s);
        sys_ppu_thread_exit(1);
    }
    active_socket[2] = list_s;

    int conn = accept(list_s, NULL, NULL);
    if (conn < 0) {
        printf("conn error: %d", conn);
        sys_ppu_thread_exit(1);
    }

    sys_net_sockinfo_t conn_info;
    sys_net_get_sockinfo(conn_s, &conn_info, 1);

    char ip_address[16];
    int sock_flag = 1;
    int res = setsockopt(conn_s, IPPROTO_TCP, TCP_NODELAY, (char *) &sock_flag, sizeof(int));
    if (res < 0) {
        printf("setsockopt error: %d", res);
        sys_ppu_thread_exit(1);
    }

    int pid = PID_BAD;
    // Wait until we're in game to start
    while (!IS_INGAME && (pid = try_get_pid(), pid != PID_BAD)) {
        sys_ppu_thread_yield();
        sys_timer_sleep(5);
    }
    vshNotify_WithIcon(ICON_NETWORK, "Autosplitter connected!");

    // Patch game to tell us when it's requested a quit
    // This replaces some logging inside the game's quit-requested callback
    unsigned int instr;
    instr = 0x386000FF;
    ps3mapi_patch_process(pid, ADDR_QUITTING_HOOK + 0, (const char*)&instr, 4);
    instr = 0x3C800170;
    ps3mapi_patch_process(pid, ADDR_QUITTING_HOOK + 4, (const char*)&instr, 4);
    instr = 0x98640000;
    ps3mapi_patch_process(pid, ADDR_QUITTING_HOOK + 8, (const char*)&instr, 4);

    int error = 0;
    GameState prev = get_current_gamestate(pid);
    while (error > 0) {
        // Game is quitting, stop reading memory and pause autosplitter
        if (prev.quitRequested) {
quit:       pid = PID_BAD;   
            error = send(conn, CMD_PAUSE, 1, 0);
            if (error < 0) break;
        // We're loading back in, re-find PID then reconnect
        } else if (IS_INGAME && pid == PID_BAD) {
            pid = try_get_pid();
            if (pid == PID_BAD) continue;

            // ToD autosplitter waits here to avoid crashes so could be a good idea
            sys_ppu_thread_yield();
            sys_timer_sleep(8);

            error = send(conn, CMD_UNPAUSE, 1, 0);
            if (error < 0) break;
        }

        if (IS_INGAME && pid != PID_BAD) {
            GameState curr = get_current_gamestate(pid);
            // Stop processing, just send the stuff ASAP
            if (curr.quitRequested)  {
                prev = curr;
                goto quit;
            }

            if (reset_needed(prev, curr)) {
                error = send(conn, CMD_RESET, 1, 0);
                if (error < 0) break;
            } else if (split_needed(prev, curr)) {
                error = send(conn, CMD_SPLIT, 1, 0);
                if (error < 0) break;
            }

            prev = curr;
        }

        sys_ppu_thread_yield();
        sys_timer_usleep(8333);
    }

    char buf[32];
    sprintf("Autosplitter exiting: %d", error);
    vshNotify_WithIcon(ICON_NETWORK, buf);

    sys_ppu_thread_exit(0);
}
